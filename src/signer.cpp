#include <pk11pub.h>
#include <secerr.h>
#include <secmodt.h>
#include <secport.h>

#include "signer.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <QProcess>
#include <QStandardPaths>
#include <QUuid>
#include <QRandomGenerator>
#include <QTemporaryFile>

#include <algorithm>
#include <cstdio>
#include <memory>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#include <poppler-form.h>
#include <poppler-qt6.h>

namespace Signer {

namespace {

QString tr(const char *text) {
    return QCoreApplication::translate("Signer", text);
}

// The app-owned NSS database, next to the signatures directory.
QString databaseDir() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
        + QStringLiteral("/signed/certificates");
}

bool hasDatabase() {
    return QFileInfo::exists(databaseDir() + QStringLiteral("/key4.db"));
}
// Point poppler's NSS backend at the app database. NSS keeps this state for
// the process, so it's set once. Nothing is written to disk until someone
// asks for a certificate (create is true): a person who never uses one never
// gets a database.
QString ensureBackend(bool create) {
    static bool done = false;
    if (done)
        return {};
    const QString dir = databaseDir();
    if (!hasDatabase()) {
        if (!create)
            return tr("there are no certificates yet");
        QDir().mkpath(dir);
        QProcess process;
        process.start(QStringLiteral("certutil"), {QStringLiteral("-N"), QStringLiteral("-d"),
                                                   QStringLiteral("sql:") + dir, QStringLiteral("--empty-password")});
        if (!process.waitForFinished(30000) || process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
            return tr("the certificate database couldn't be created (is nss installed?)");
    }
    Poppler::setNSSDir(dir);
    Poppler::setActiveCryptoSignBackend(Poppler::CryptoSignBackend::NSS);
    done = true;
    return {};
}

// A subject attribute's value as the hex of a DER UTF8String, which certutil
// takes as is, so a comma, quote, or leading # in a name stays part of it.
QString subjectValue(const QString &value) {
    const QByteArray text = value.toUtf8();
    QByteArray length;
    for (qsizetype n = text.size(); n > 0 || length.isEmpty(); n >>= 8)
        length.prepend(char(n & 0xff));
    if (text.size() >= 0x80)
        length.prepend(char(0x80 | length.size()));
    return QLatin1Char('#') + QString::fromLatin1((QByteArray(1, '\x0c') + length + text).toHex());
}

using Slot = std::unique_ptr<PK11SlotInfo, decltype(&PK11_FreeSlot)>;

Slot findTokenSlot(const QString &name) {
    Slot slot(nullptr, PK11_FreeSlot);
    if (name.isEmpty() || name.contains(QLatin1Char(':')) || !ensureBackend(false).isEmpty())
        return slot;
    std::unique_ptr<PK11SlotList, decltype(&PK11_FreeSlotList)> tokenSlots(
        PK11_GetAllTokens(CKM_INVALID_MECHANISM, PR_FALSE, PR_FALSE, nullptr), PK11_FreeSlotList);
    if (!tokenSlots)
        return slot;
    for (auto *entry = tokenSlots->head; entry; entry = entry->next) {
        if (PK11_IsInternal(entry->slot) || !PK11_IsPresent(entry->slot))
            continue;
        const char *label = PK11_GetTokenName(entry->slot);
        if (!label || QString::fromUtf8(label) != name)
            continue;
        if (slot)
            return Slot(nullptr, PK11_FreeSlot);
        slot.reset(PK11_ReferenceSlot(entry->slot));
    }
    if (slot && !PK11_NeedLogin(slot.get()))
        slot.reset();
    return slot;
}

QByteArray slotIdentity(PK11SlotInfo *slot) {
    CK_TOKEN_INFO info{};
    if (!slot || !PK11_IsPresent(slot) || PK11_GetTokenInfo(slot, &info) != SECSuccess)
        return {};
    const QByteArray serial(reinterpret_cast<const char *>(info.serialNumber), sizeof(info.serialNumber));
    if (serial.contains('\0') || serial.trimmed().isEmpty())
        return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(QByteArrayView(reinterpret_cast<const char *>(info.manufacturerID), sizeof(info.manufacturerID)));
    hash.addData(QByteArrayView(reinterpret_cast<const char *>(info.model), sizeof(info.model)));
    hash.addData(serial);
    return hash.result();
}

// Keeps PINs and passwords out of reach while they are in use: the process is
// not dumpable, so other processes of the user can't read its memory through
// /proc or ptrace. Only for the operation itself, because a non-dumpable
// process also hides /proc/<pid>/root, which the desktop portal's file
// chooser needs. Core dumps stay off for the whole process (RLIMIT_CORE, set
// in main). Nested guards leave the state to the outermost one.
class ProtectedMemory {
public:
    ProtectedMemory() {
#ifdef __linux__
        m_restore = prctl(PR_GET_DUMPABLE) == 1 && prctl(PR_SET_DUMPABLE, 0) == 0;
        m_ok = prctl(PR_GET_DUMPABLE) == 0;
#else
        m_ok = true;
#endif
    }
    ~ProtectedMemory() {
#ifdef __linux__
        if (m_restore)
            prctl(PR_SET_DUMPABLE, 1);
#endif
    }
    ProtectedMemory(const ProtectedMemory &) = delete;
    ProtectedMemory &operator=(const ProtectedMemory &) = delete;

    bool ok() const { return m_ok; }

private:
    bool m_restore = false;
    bool m_ok = false;
};

class TokenSession {
public:
    explicit TokenSession(const QString &name) : m_slot(findTokenSlot(name)) {}
    ~TokenSession() { close(); }

    QByteArray identity() const { return slotIdentity(m_slot.get()); }

    bool authenticate(const QString &pin) {
        if (!m_slot || pin.isEmpty() || pin.contains(QChar(u'\0')) || PK11_ProtectedAuthenticationPath(m_slot.get()))
            return false;
        QByteArray bytes = pin.toUtf8();
        m_needsLogout = true;
        // Unlike PK11_Authenticate, this requires a fresh login even if the slot was logged in.
        const auto status = PK11_CheckUserPassword(m_slot.get(), bytes.constData());
        bytes.fill('\0');
        return status == SECSuccess;
    }

    bool close() {
        if (!m_needsLogout)
            return true;
        m_needsLogout = false;
        return PK11_Logout(m_slot.get()) == SECSuccess || PORT_GetError() == SEC_ERROR_TOKEN_NOT_LOGGED_IN;
    }

private:
    Slot m_slot;
    bool m_needsLogout = false;
};

}
QStringList tokenNames() {
    if (!ensureBackend(false).isEmpty())
        return {};
    std::unique_ptr<PK11SlotList, decltype(&PK11_FreeSlotList)> tokenSlots(
        PK11_GetAllTokens(CKM_INVALID_MECHANISM, PR_FALSE, PR_FALSE, nullptr), PK11_FreeSlotList);
    if (!tokenSlots)
        return {};
    QMap<QString, PK11SlotInfo *> byName;
    for (auto *entry = tokenSlots->head; entry; entry = entry->next) {
        if (PK11_IsInternal(entry->slot) || !PK11_IsPresent(entry->slot))
            continue;
        const char *name = PK11_GetTokenName(entry->slot);
        if (name && *name) {
            const QString tokenName = QString::fromUtf8(name);
            // NSS nicknames use ':' between the token name and certificate nickname.
            if (!tokenName.contains(QLatin1Char(':')))
                byName.insert(tokenName, byName.contains(tokenName) ? nullptr : entry->slot);
        }
    }
    QStringList names;
    for (auto it = byName.cbegin(); it != byName.cend(); ++it) {
        if (it.value() && PK11_NeedLogin(it.value()) && !PK11_ProtectedAuthenticationPath(it.value()))
            names.append(it.key());
    }
    return names;
}

QByteArray tokenIdentity(const QString &tokenName) {
    return slotIdentity(findTokenSlot(tokenName).get());
}

PinState tokenPinState(const QString &tokenName) {
    const Slot slot = findTokenSlot(tokenName);
    CK_TOKEN_INFO info{};
    if (!slot || !PK11_IsPresent(slot.get()) || PK11_GetTokenInfo(slot.get(), &info) != SECSuccess)
        return PinState::Unknown;
    if (info.flags & CKF_USER_PIN_LOCKED)
        return PinState::Locked;
    if (info.flags & CKF_USER_PIN_FINAL_TRY)
        return PinState::FinalTry;
    if (info.flags & CKF_USER_PIN_COUNT_LOW)
        return PinState::CountLow;
    return PinState::Ok;
}

namespace {

QList<Certificate> listCertificates(const QString &tokenName) {
    QList<Certificate> out;
    const QVector<Poppler::CertificateInfo> certs = Poppler::getAvailableSigningCertificates();
    for (const Poppler::CertificateInfo &cert : certs) {
        Certificate entry;
        entry.nickname = cert.nickName();
        if (tokenName.isEmpty() ? entry.nickname.contains(QLatin1Char(':'))
                                : !entry.nickname.startsWith(tokenName + QLatin1Char(':')))
            continue;
        entry.commonName = cert.subjectInfo(Poppler::CertificateInfo::EntityInfoKey::CommonName);
        entry.organization = cert.subjectInfo(Poppler::CertificateInfo::EntityInfoKey::Organization);
        const QByteArray certificateData = cert.certificateData();
        if (!certificateData.isEmpty())
            entry.fingerprint = QCryptographicHash::hash(certificateData, QCryptographicHash::Sha256);
        out.append(entry);
    }
    return out;
}

}

QList<Certificate> certificates(const QString &tokenName, const QString &pin, const QByteArray &expectedIdentity) {
    if (!ensureBackend(false).isEmpty())
        return {};
    if (tokenName.isEmpty())
        return listCertificates({});
    const ProtectedMemory memory;
    if (!memory.ok())
        return {};
    TokenSession session(tokenName);
    if (expectedIdentity.isEmpty() || session.identity() != expectedIdentity || !session.authenticate(pin))
        return {};
    const auto out = listCertificates(tokenName);
    if (!session.close() || session.identity() != expectedIdentity)
        return {};
    return out;
}

QString createCertificate(const QString &name, const QString &organization, QString *nickname) {
    const QString commonName = name.trimmed();
    if (commonName.isEmpty())
        return tr("A name is needed for the certificate.");
    const QString org = organization.trimmed().isEmpty() ? commonName : organization.trimmed();

    if (const QString failure = ensureBackend(true); !failure.isEmpty())
        return failure;
    const QString dir = databaseDir();

    // certutil needs a seed file for key generation; the nickname is a unique
    // id (the Common Name is what viewers show).
    QString noisePath;
    QTemporaryFile noise(QDir::tempPath() + QStringLiteral("/signed-noise-XXXXXX"));
    if (noise.open()) {
        noise.write(QUuid::createUuid().toRfc4122() + QUuid::createUuid().toRfc4122());
        noisePath = noise.fileName();
        noise.close();
    }
    if (noisePath.isEmpty())
        return tr("couldn't create a temporary file");

    const QString nick = QUuid::createUuid().toString(QUuid::WithoutBraces);
    QProcess process;
    process.start(QStringLiteral("certutil"), {
        QStringLiteral("-S"), QStringLiteral("-d"), QStringLiteral("sql:") + dir,
        QStringLiteral("-n"), nick, QStringLiteral("-x"), QStringLiteral("-t"), QStringLiteral("CT,,"),
        // self-signed certs all share the same issuer (themselves), so the
        // serial must differ between them
        QStringLiteral("-m"), QString::number(QRandomGenerator::global()->generate64() % 999999999),
        QStringLiteral("-s"), QStringLiteral("CN=%1, O=%2").arg(subjectValue(commonName), subjectValue(org)),
        QStringLiteral("-k"), QStringLiteral("rsa"), QStringLiteral("-g"), QStringLiteral("2048"),
        QStringLiteral("-v"), QStringLiteral("1200"), QStringLiteral("-Z"), QStringLiteral("SHA256"),
        QStringLiteral("--keyUsage"), QStringLiteral("digitalSignature,nonRepudiation"),
        QStringLiteral("-z"), noisePath,
    });
    if (!process.waitForFinished(30000))
        return tr("the certificate couldn't be created.");
    QFile::remove(noisePath);
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        const QString output = QString::fromLocal8Bit(process.readAllStandardError().trimmed());
        return tr("the certificate couldn't be created: %1").arg(output);
    }

    if (nickname)
        *nickname = nick;
    return {};
}

bool removeCertificate(const QString &nickname) {
    if (!hasDatabase())
        return false;
    QProcess process;
    process.start(QStringLiteral("certutil"), {QStringLiteral("-F"), QStringLiteral("-d"),
                                               QStringLiteral("sql:") + databaseDir(), QStringLiteral("-n"), nickname});
    return process.waitForFinished(30000) && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
}

QString importCertificate(const QString &path, const QString &password,
                          bool *needsPassword, QString *nickname) {
    if (const QString failure = ensureBackend(true); !failure.isEmpty())
        return failure;
    const ProtectedMemory memory;
    if (!memory.ok())
        return tr("Could not protect the password in memory.");

    const QList<Certificate> before = certificates();

    // A password goes through a private file rather than the command line,
    // where any process could read it from /proc while pk12util runs.
    QTemporaryFile passwordFile;
    QStringList passwordArgs{QStringLiteral("-W"), QString()};
    if (!password.isEmpty()) {
        if (!passwordFile.open())
            return tr("couldn't create a temporary file");
        passwordFile.write(password.toUtf8());
        passwordFile.close();
        passwordArgs = {QStringLiteral("-w"), passwordFile.fileName()};
    }
    QProcess process;
    process.start(QStringLiteral("pk12util"), QStringList{
        QStringLiteral("-i"), path,
        QStringLiteral("-d"), QStringLiteral("sql:") + databaseDir(),
        QStringLiteral("-K"), QString(),
    } + passwordArgs);
    if (!process.waitForFinished(30000))
        return tr("the certificate couldn't be imported.");

    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        if (needsPassword)
            *needsPassword = password.isEmpty();
        const QString output = QString::fromLocal8Bit(process.readAllStandardError().trimmed());
        return tr("import failed (exit %1, file %2): %3")
            .arg(process.exitCode()).arg(path, output);
    }

    // The nickname comes from the file; find what's new since the import.
    const QList<Certificate> after = certificates();
    for (const Certificate &cert : after) {
        const bool known = std::any_of(before.cbegin(), before.cend(),
                                       [&](const Certificate &c) { return c.nickname == cert.nickname; });
        if (!known) {
            if (nickname)
                *nickname = cert.nickname;
            return {};
        }
    }
    return tr("the certificate is already in the database.");
}

Result sign(const QString &path, const QString &certNickname, const QString &password,
            const QString &expectedFingerprint, const QByteArray &expectedTokenIdentity) {
    const ProtectedMemory memory;
    if (!memory.ok())
        return {false, false, tr("Could not protect the password in memory.")};
    const int separator = certNickname.indexOf(QLatin1Char(':'));
    const bool token = separator > 0;
#ifndef SIGNED_POPPLER_HAS_PADES
    if (token)
        return {false, false, tr("Token signing requires Poppler 26.09 or newer.")};
#endif
    if (const QString failure = ensureBackend(false); !failure.isEmpty())
        return {false, false, failure};

    std::unique_ptr<Poppler::Document> document = Poppler::Document::load(path);
    if (!document)
        return {false, false, tr("the PDF couldn't be reopened for signing")};
    std::unique_ptr<Poppler::PDFConverter> converter = document->pdfConverter();
    if (!converter)
        return {false, false, tr("this poppler can't sign")};

    const QString tokenName = token ? certNickname.left(separator) : QString();
    TokenSession session(tokenName);
    QString commonName;
    if (token) {
        if (expectedFingerprint.isEmpty() || expectedTokenIdentity.isEmpty() ||
            session.identity() != expectedTokenIdentity || !session.authenticate(password))
            return {false, false, tr("Token certificate unavailable. Check the token and PIN before retrying.")};
        const auto available = listCertificates(tokenName);
        const auto match = std::find_if(available.cbegin(), available.cend(), [&](const Certificate &cert) {
            return cert.nickname == certNickname && cert.fingerprint.toHex() == expectedFingerprint.toLatin1();
        });
        if (match == available.cend() || session.identity() != expectedTokenIdentity)
            return {false, false, tr("Token certificate unavailable. Check the token and PIN before retrying.")};
        commonName = match->commonName;
    }

    // poppler signs to a new file; a temp sibling keeps a failure from
    // touching what's already there.
    QTemporaryFile temp(QFileInfo(path).absolutePath() + QStringLiteral("/.signed-XXXXXX.pdf"));
    temp.setAutoRemove(false);
    if (!temp.open())
        return {false, false, tr("couldn't create a temporary file")};
    const QString tempName = temp.fileName();
    temp.close();

    // A signature field with no area and no text renders nothing: the
    // signature is in the file, not on the page. The placed stamp is the
    // visual part.
    Poppler::PDFConverter::NewSignatureData data;
    data.setCertNickname(certNickname);
    data.setPassword(token ? password : QString());
#ifdef SIGNED_POPPLER_HAS_PADES
    if (token)
        data.setRequestedSignatureType(Poppler::SMimeSignatureType::ETSI_CAdES_B);
#endif
    data.setPage(0);
    data.setBoundingRectangle(QRectF());
    data.setSignatureText(QStringLiteral(" "));
    data.setFontSize(10);
    data.setBorderWidth(0);
    converter->setOutputFileName(tempName);

    const bool signedOk = converter->sign(data);
    if (!session.close() || (token && session.identity() != expectedTokenIdentity)) {
        QFile::remove(tempName);
        return {false, false, tr("Token certificate unavailable. Check the token and PIN before retrying.")};
    }
    if (!signedOk) {
        QFile::remove(tempName);
        using SR = Poppler::PDFConverter::SigningResult;
        switch (converter->lastSigningResult()) {
        case SR::UserCancelled:
            return {false, true, tr("signing was cancelled")};
        case SR::KeyMissing:
            return {false, false, tr("the certificate is no longer in the database")};
        case SR::BadPassphrase:
            return {false, false, tr("the passphrase didn't work")};
        case SR::WriteFailed:
            return {false, false, tr("the file couldn't be written")};
        default: {
            const Poppler::ErrorString details = converter->lastSigningErrorDetails();
            if (details.type == Poppler::ErrorStringType::UserString && !details.data.toString().isEmpty())
                return {false, false, details.data.toString()};
            return {false, false, tr("signing failed")};
        }
        }
    }

    if (!expectedFingerprint.isEmpty()) {
        bool verified = false;
        auto signedDocument = Poppler::Document::load(tempName);
        if (signedDocument) {
            for (const auto &signature : signedDocument->signatures()) {
                const auto validation = signature->validateAsync(Poppler::FormFieldSignature::ValidateOptions());
                const auto info = validation.first;
                signature->validateResult();
                const QByteArray certData = info.certificateInfo().certificateData();
                const QByteArray fingerprint = QCryptographicHash::hash(certData, QCryptographicHash::Sha256).toHex();
                if (!certData.isEmpty() && info.signatureStatus() == Poppler::SignatureValidationInfo::SignatureValid &&
                    info.signsTotalDocument() && fingerprint == expectedFingerprint.toLatin1()) {
                    verified = true;
                    break;
                }
            }
        }
        if (!verified) {
            QFile::remove(tempName);
            return {false, false, tr("the signature or selected certificate could not be verified")};
        }
    }

    // The temp file was created private; the signed copy keeps the
    // permissions the unsigned one had.
    QFile::setPermissions(tempName, QFile::permissions(path));

    // Swap the signed temp file into place in one step, so a crash leaves
    // either the unsigned copy or the signed one, never neither.
    if (std::rename(QFile::encodeName(tempName).constData(), QFile::encodeName(path).constData()) != 0) {
        QFile::remove(tempName);
        return {false, false, tr("the signed file couldn't replace the original")};
    }
    return {true, false, {}, commonName};
}

}
