#include "backend.h"

#include <QDate>
#include <QDir>
#include <QFileInfo>
#include <QEventLoop>
#include <QLocale>
#include <QMap>
#include <QMetaMethod>
#include <QRegularExpression>
#include <QTemporaryDir>

#include <cstdio>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>


#include <poppler-qt6.h>

#include "filepicker.h"
#include "pageprovider.h"
#include "signer.h"
#include "stamper.h"

namespace {

constexpr qreal DefaultSignatureWidth = 108;  // an inch and a half
constexpr qreal DefaultTextSize = 12;

bool isSha256Hex(const QString &value) {
    const QByteArray text = value.toLatin1();
    return text.size() == 64 && QByteArray::fromHex(text).toHex() == text;
}

bool samePath(const QString &a, const QString &b) {
    const QFileInfo left(a), right(b);
    if (left.exists() && right.exists())
        return left.canonicalFilePath() == right.canonicalFilePath();
    return left.absoluteFilePath() == right.absoluteFilePath();
}

// A process that dies mid-save leaves its ".signed-XXXXXX" directory, with an
// unsigned copy in it, next to the target. Clear out the old ones: only
// directories of that exact name, owned by this user, untouched for an hour,
// holding nothing but regular files. Everything goes through directory file
// descriptors opened with O_NOFOLLOW, so a path swapped for a symlink after
// the checks can't redirect a deletion; anything else stays.
void removeStaleTransactions(const QString &directory) {
    constexpr time_t MaximumAge = 60 * 60;
    static const QRegularExpression pattern(QStringLiteral("^\\.signed-[A-Za-z0-9]{6}$"));
    const time_t cutoff = time(nullptr) - MaximumAge;
    const uid_t user = geteuid();
    auto isOld = [&](const struct stat &info) { return info.st_mtime < cutoff; };
    auto entries = [](int fd) {
        QList<QByteArray> names;
        const int copy = dup(fd);
        if (copy < 0)
            return std::optional<QList<QByteArray>>();
        DIR *stream = fdopendir(copy);
        if (!stream) {
            close(copy);
            return std::optional<QList<QByteArray>>();
        }
        while (const dirent *entry = readdir(stream)) {
            const QByteArray name(entry->d_name);
            if (name != "." && name != "..")
                names.append(name);
        }
        closedir(stream);
        return std::optional<QList<QByteArray>>(names);
    };

    const int parent = open(QFile::encodeName(directory).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (parent < 0)
        return;
    const auto names = entries(parent);
    for (const QByteArray &name : names.value_or(QList<QByteArray>())) {
        if (!pattern.match(QFile::decodeName(name)).hasMatch())
            continue;
        struct stat info;
        if (fstatat(parent, name.constData(), &info, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(info.st_mode) ||
            info.st_uid != user || !isOld(info))
            continue;
        const int transaction = openat(parent, name.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (transaction < 0)
            continue;
        struct stat opened;
        const auto files = entries(transaction);
        bool removable = fstat(transaction, &opened) == 0 && opened.st_dev == info.st_dev &&
                         opened.st_ino == info.st_ino && files.has_value();
        for (const QByteArray &file : files.value_or(QList<QByteArray>())) {
            struct stat child;
            if (!removable || fstatat(transaction, file.constData(), &child, AT_SYMLINK_NOFOLLOW) != 0 ||
                !S_ISREG(child.st_mode) || child.st_uid != user || !isOld(child)) {
                removable = false;
                break;
            }
        }
        if (removable) {
            for (const QByteArray &file : *files)
                unlinkat(transaction, file.constData(), 0);
        }
        close(transaction);
        if (removable)
            unlinkat(parent, name.constData(), AT_REMOVEDIR);
    }
    close(parent);
}

}

Backend::Backend(FilePicker *picker, PageProvider *pages, SignatureLibrary *signatures,
                 QSettings *settings, QObject *parent)
    : QObject(parent), m_picker(picker), m_pages(pages), m_signatures(signatures), m_settings(settings) {
    connect(&m_items, &ItemModel::revisionChanged, this, &Backend::dirtyChanged);
    if (m_picker) {
        connect(m_picker, &FilePicker::pdfSelected, this, [this](const QUrl &url) { openUrl(url); });
        connect(m_picker, &FilePicker::imageSelected, this, [this](const QUrl &url) {
            m_settings->setValue("imageFolder", QFileInfo(url.toLocalFile()).absolutePath());
            loadSignatureImage(url.toLocalFile());
        });
        connect(m_picker, &FilePicker::p12Selected, this, [this](const QUrl &url) {
            m_settings->setValue("certFolder", QFileInfo(url.toLocalFile()).absolutePath());
            import(url.toLocalFile(), QString());
        });
        connect(m_picker, &FilePicker::saveSelected, this, [this](const QUrl &url) { saveTo(url.toLocalFile()); });
        connect(m_picker, &FilePicker::failed, this, &Backend::setNotice);
    }
}

QString Backend::fileName() const {
    return QFileInfo(m_path).fileName();
}

qreal Backend::widestPage() const {
    qreal widest = 0;
    for (const QSizeF &size : m_pageSizes)
        widest = std::max(widest, size.width());
    return widest > 0 ? widest : 612;
}

qreal Backend::pageWidth(int page) const {
    return page >= 0 && page < m_pageSizes.size() ? m_pageSizes.at(page).width() : 612;
}

qreal Backend::pageHeight(int page) const {
    return page >= 0 && page < m_pageSizes.size() ? m_pageSizes.at(page).height() : 792;
}

void Backend::setNotice(const QString &notice) {
    if (m_notice == notice)
        return;
    m_notice = notice;
    emit noticeChanged();
}

void Backend::clearNotice() {
    setNotice({});
}

void Backend::open() {
    if (m_picker && !secretEntryActive())
        m_picker->openPdf(m_settings->value("folder").toString());
}

bool Backend::openUrl(const QUrl &url) {
    const QString path = url.isLocalFile() ? url.toLocalFile() : url.toString();
    const QString name = QFileInfo(path).fileName();
    if (!QFileInfo(path).isFile()) {
        setNotice(tr("Can't find %1.").arg(name));
        return false;
    }

    std::unique_ptr<Poppler::Document> document = Poppler::Document::load(path);
    if (!document) {
        setNotice(tr("%1 isn't a PDF Signed can read.").arg(name));
        return false;
    }
    if (document->isLocked()) {
        setNotice(tr("%1 is password protected.").arg(name));
        return false;
    }
    // Saving goes through qpdf, so make sure it can read the file too before
    // anyone spends time signing it.
    QString error;
    if (Stamper::pageSizes(path, &error).isEmpty()) {
        setNotice(tr("Can't sign %1: %2").arg(name, error));
        return false;
    }

    QList<QSizeF> sizes;
    for (int i = 0; i < document->numPages(); ++i) {
        std::unique_ptr<Poppler::Page> page = document->page(i);
        sizes.append(page ? page->pageSizeF() : QSizeF(612, 792));
    }
    if (sizes.isEmpty()) {
        setNotice(tr("%1 has no pages.").arg(name));
        return false;
    }

    m_path = QFileInfo(path).absoluteFilePath();
    m_pageSizes = sizes;
    ++m_generation;
    if (m_pages)
        m_pages->setDocument(m_path, m_generation);
    m_items.clear();
    m_items.setPageSizes(sizes);
    m_savedItems.clear();
    m_settings->setValue("folder", QFileInfo(m_path).absolutePath());
    setNotice({});
    emit documentChanged();
    emit dirtyChanged();
    return true;
}

void Backend::save() {
    if (!hasDocument() || !m_picker || secretEntryActive())
        return;
    const QFileInfo source(m_path);
    m_picker->savePdf(QUrl::fromLocalFile(source.absoluteDir().filePath(source.completeBaseName() + "-signed.pdf")));
}

bool Backend::saveTo(const QString &target) {
    if (!hasDocument() || target.isEmpty())
        return false;
    if (samePath(target, m_path)) {
        setNotice(tr("Save the signed copy under a new name — the original stays as it is."));
        return false;
    }

    const QList<Item> items = m_items.items();
    struct Binding { QString identity; QString fingerprint; };
    QMap<QString, Binding> bindings;
    for (const Item &item : items) {
        const QString &key = item.certificateId;
        if (key.isEmpty())
            continue;
        const Binding binding{item.tokenIdentity, item.certificateFingerprint};
        if ((key.contains(QLatin1Char(':')) && (!isSha256Hex(binding.identity) || !isSha256Hex(binding.fingerprint))) ||
            (bindings.contains(key) && (bindings.value(key).identity != binding.identity ||
                                        bindings.value(key).fingerprint != binding.fingerprint))) {
            setNotice(tr("Token identity changed or is unavailable. Select the certificate again."));
            return false;
        }
        bindings.insert(key, binding);
    }

    std::unique_ptr<QTemporaryDir> transaction;
    QString output = target;
    if (!bindings.isEmpty()) {
        const QFileInfo targetInfo(target);
        removeStaleTransactions(targetInfo.absolutePath());
        transaction = std::make_unique<QTemporaryDir>(targetInfo.absoluteDir().filePath(QStringLiteral(".signed-XXXXXX")));
        if (!transaction->isValid()) {
            setNotice(tr("Couldn't save: %1").arg(tr("Could not create a temporary directory.")));
            return false;
        }
        output = transaction->filePath(QStringLiteral("document.pdf"));
    }
    const Stamper::Result result = Stamper::stamp(m_path, output, m_items.stamps());
    if (!result.error.isEmpty()) {
        setNotice(tr("Couldn't save: %1").arg(result.error));
        return false;
    }

    const QList<Signer::Certificate> available = bindings.isEmpty() ? QList<Signer::Certificate>() : Signer::certificates();
    QString failure;
    bool cancelled = false;
    QStringList signedWith;
    if (!bindings.isEmpty()) {
        for (auto it = bindings.cbegin(); it != bindings.cend(); ++it) {
            const QString &id = it.key();
            const Binding &binding = it.value();
            QString description = id;
            for (const Signer::Certificate &cert : available) {
                if (cert.nickname != id)
                    continue;
                description = cert.commonName.isEmpty() ? cert.nickname : cert.commonName;
                break;
            }
            QString pin;
            const int separator = id.indexOf(QLatin1Char(':'));
            if (separator > 0) {
                const QString tokenName = id.left(separator);
                if (tokenIdentity(tokenName) != binding.identity) {
                    failure = tr("Token identity changed or is unavailable. Select the certificate again.");
                    break;
                }
                if (!isSignalConnected(QMetaMethod::fromSignal(&Backend::tokenPinRequested))) {
                    failure = tr("Token certificate unavailable. Check the token and PIN before retrying.");
                    break;
                }
                if (Signer::tokenPinState(tokenName) == Signer::PinState::Locked) {
                    failure = tr("The token's PIN is locked. Unlock it with the token's own tool, then try again.");
                    break;
                }
                QEventLoop wait;
                bool pinCancelled = true;
                bool answered = false;
                const auto connection = connect(this, &Backend::tokenPinResponse, &wait,
                                                [&](const QString &value, bool wasCancelled) {
                    pin = value;
                    pinCancelled = wasCancelled;
                    answered = true;
                    wait.quit();
                });
                emit tokenPinRequested(tokenName);
                if (!answered)
                    wait.exec();
                disconnect(connection);
                if (pinCancelled) {
                    cancelled = true;
                    break;
                }
                if (tokenIdentity(tokenName) != binding.identity) {
                    pin.fill(QChar());
                    pin.clear();
                    failure = tr("Token identity changed or is unavailable. Select the certificate again.");
                    break;
                }
            }
            const Signer::Result outcome = Signer::sign(output, id, pin, binding.fingerprint,
                                                       QByteArray::fromHex(binding.identity.toLatin1()));
            pin.fill(QChar());
            pin.clear();
            if (!outcome.ok) {
                failure = outcome.error;
                cancelled = outcome.cancelled;
                break;
            }
            if (separator > 0 && tokenIdentity(id.left(separator)) != binding.identity) {
                failure = tr("Token identity changed or is unavailable. Select the certificate again.");
                break;
            }
            signedWith.append(outcome.commonName.isEmpty() ? description : outcome.commonName);
        }
    }

    if (cancelled) {
        setNotice(tr("Signing was cancelled; no file was saved."));
        return false;
    }
    if (!failure.isEmpty()) {
        setNotice(tr("Signing failed; no file was saved: %1").arg(failure));
        return false;
    }
    if (transaction && std::rename(QFile::encodeName(output).constData(), QFile::encodeName(target).constData()) != 0) {
        setNotice(tr("Couldn't save: %1").arg(tr("Could not save %1.").arg(QFileInfo(target).fileName())));
        return false;
    }
    m_savedItems = items;
    emit dirtyChanged();
    emit saved();

    if (!signedWith.isEmpty())
        setNotice(tr("Saved %1, signed with %2").arg(QFileInfo(target).fileName(), signedWith.join(QStringLiteral(", "))));
    else
        setNotice(result.warning.isEmpty() ? tr("Saved %1").arg(QFileInfo(target).fileName()) : result.warning);
    return true;
}

QString Backend::lastSignature() const {
    const QString name = m_settings->value("lastSignature").toString();
    return m_signatures->contains(name) ? name : QString();
}

int Backend::placeSignature(const QString &name, int page, qreal centerX, qreal centerY) {
    const QImage image = m_signatures->image(name);
    if (image.isNull() || page < 0 || page >= pageCount()) {
        setNotice(tr("Can't find the signature “%1”.").arg(name));
        return -1;
    }
    qreal width = m_settings->value("signatureWidth/" + name, DefaultSignatureWidth).toReal();
    width = std::min(width, pageWidth(page) * .8);
    const qreal height = width * image.height() / image.width();
    const int row = m_items.addSignature(page, image,
                                         QRectF(centerX - width / 2, centerY - height / 2, width, height),
                                         m_settings->value("signatureKey/" + name).toString(),
                                         m_settings->value("signatureTokenIdentity/" + name).toString(),
                                         m_settings->value("signatureCertFingerprint/" + name).toString());
    m_settings->setValue("lastSignature", name);
    m_signatureNames.insert(m_items.items().at(row).imageId, name);
    emit lastSignatureChanged();
    return row;
}

qreal Backend::textSize() const {
    return m_settings->value("textSize", DefaultTextSize).toReal();
}

int Backend::placeText(int page, qreal x, qreal centerY, const QString &text, bool fromLeft) {
    if (page < 0 || page >= pageCount())
        return -1;
    Item probe;
    probe.text = text;
    probe.fontSize = textSize();
    const QSizeF size = probe.size();
    const qreal left = fromLeft ? x : x - size.width() / 2;
    return m_items.addText(page, left, centerY - size.height() / 2, text, probe.fontSize);
}

int Backend::placeSignedText(int page, qreal x, qreal centerY, const QString &text, const QString &certificateId,
                             const QString &tokenIdentity, const QString &certificateFingerprint) {
    if (page < 0 || page >= pageCount() || text.trimmed().isEmpty() || certificateId.isEmpty() ||
        (certificateId.contains(QLatin1Char(':')) && (!isSha256Hex(tokenIdentity) || !isSha256Hex(certificateFingerprint))))
        return -1;
    Item probe;
    probe.text = text;
    probe.fontSize = textSize();
    const QSizeF size = probe.size();
    return m_items.addSignedText(page, x - size.width() / 2, centerY - size.height() / 2,
                                 text, probe.fontSize, certificateId, tokenIdentity, certificateFingerprint);
}

// The locale's own short date, with the full year: a signed document should
// never be ambiguous about the century.
QString Backend::currentDate() {
    const QLocale locale = QLocale::system();
    QString format = locale.dateFormat(QLocale::ShortFormat);
    if (!format.contains(QLatin1String("yyyy")))
        format.replace(QLatin1String("yy"), QLatin1String("yyyy"));
    return locale.toString(QDate::currentDate(), format);
}

// Remembers how big the user likes each signature and their text, so the next
// placement starts there.
void Backend::rememberSize(int row) {
    if (row < 0 || row >= m_items.count())
        return;
    const Item &item = m_items.items().at(row);
    if (item.kind == Item::Text) {
        m_settings->setValue("textSize", item.fontSize);
        return;
    }
    const QString name = m_signatureNames.value(item.imageId);
    if (!name.isEmpty())
        m_settings->setValue("signatureWidth/" + name, item.width);
}

void Backend::chooseSignatureImage() {
    if (m_picker && !secretEntryActive())
        m_picker->openImage(m_settings->value("imageFolder").toString());
}

bool Backend::loadSignatureImage(const QString &path) {
    QString error;
    const QImage image = SignatureLibrary::load(path, &error);
    if (image.isNull()) {
        setNotice(error);
        return false;
    }
    m_previewSource = image;
    m_previewName = m_signatures->count() == 0 ? tr("Signature") : QString();
    updatePreview();
    emit signatureImageReady();
    return true;
}

void Backend::setPreviewThreshold(qreal threshold) {
    if (qFuzzyCompare(threshold, m_previewThreshold))
        return;
    m_previewThreshold = threshold;
    updatePreview();
}

void Backend::updatePreview() {
    m_preview = SignatureLibrary::removeBackground(m_previewSource, m_previewThreshold);
    ++m_previewRevision;
    emit previewChanged();
}

QImage Backend::previewImage(const QString &which) const {
    return which.startsWith(QLatin1String("source")) ? m_previewSource : m_preview;
}

QString Backend::saveSignature(const QString &name, const QString &organization, const QString &certId,
                               const QString &tokenIdentity, const QString &certificateFingerprint) {
    if (const QString invalid = m_signatures->validateName(name); !invalid.isEmpty())
        return invalid;
    if (m_preview.isNull())
        return tr("There's no signature in that image.");

    // The dialog sends a certificate id, "new" for a fresh self-signed one
    // made for this signature (Common Name = name, Organization =
    // organization), or nothing for no certificate at all. A new one is made
    // first, so failing to make it leaves the saved signature as it was.
    QString bound = certId;
    if (bound == QLatin1String("new")) {
        const QString failure = Signer::createCertificate(name, organization, &bound);
        if (!failure.isEmpty())
            return failure;
    }

    const QString keyName = name.trimmed();
    const QString previousKey = m_settings->value("signatureKey/" + keyName).toString();
    QString boundIdentity = tokenIdentity;
    QString boundFingerprint = certificateFingerprint;
    if (bound == previousKey && !bound.isEmpty()) {
        if (boundIdentity.isEmpty())
            boundIdentity = m_settings->value("signatureTokenIdentity/" + keyName).toString();
        if (boundFingerprint.isEmpty())
            boundFingerprint = m_settings->value("signatureCertFingerprint/" + keyName).toString();
    }
    if (bound.contains(QLatin1Char(':')) &&
        (!isSha256Hex(boundIdentity) || !isSha256Hex(boundFingerprint) ||
         this->tokenIdentity(bound.section(QLatin1Char(':'), 0, 0)) != boundIdentity))
        return tr("Token identity changed or is unavailable. Select the certificate again.");

    const QString error = m_signatures->add(name, m_preview);
    if (!error.isEmpty()) {
        if (certId == QLatin1String("new"))
            Signer::removeCertificate(bound);
        return error;
    }
    // A replaced signature should start at its new natural size.
    m_settings->remove("signatureWidth/" + name.trimmed());
    if (bound.isEmpty())
        m_settings->remove("signatureKey/" + keyName);
    else
        m_settings->setValue("signatureKey/" + keyName, bound);
    m_settings->remove("signatureTokenIdentity/" + keyName);
    m_settings->remove("signatureCertFingerprint/" + keyName);
    if (!boundIdentity.isEmpty())
        m_settings->setValue("signatureTokenIdentity/" + keyName, boundIdentity);
    if (!boundFingerprint.isEmpty())
        m_settings->setValue("signatureCertFingerprint/" + keyName, boundFingerprint);
    m_settings->setValue("lastSignature", name.trimmed());
    emit lastSignatureChanged();
    m_previewSource = {};
    m_preview = {};
    ++m_previewRevision;
    emit previewChanged();
    return {};
}

void Backend::removeSignature(const QString &name) {
    // Its size and seal go only with the image, so one that stays keeps them.
    if (!m_signatures->remove(name)) {
        setNotice(tr("Couldn't delete “%1”.").arg(name));
        return;
    }
    m_settings->remove("signatureWidth/" + name);
    m_settings->remove("signatureKey/" + name);
    m_settings->remove("signatureTokenIdentity/" + name);
    m_settings->remove("signatureCertFingerprint/" + name);
    emit lastSignatureChanged();
}

void Backend::importCertificate() {
    if (m_picker && !secretEntryActive())
        m_picker->openCertificate(m_settings->value("certFolder").toString());
}

void Backend::importCertificatePassword(const QString &password) {
    // copy: import() clears m_pendingImport, which would reach this string
    const QString path = m_pendingImport;
    import(path, password);
}

void Backend::cancelImport() {
    m_pendingImport.clear();
}

void Backend::import(const QString &path, const QString &password) {
    if (path.isEmpty())
        return;
    m_pendingImport.clear();
    bool needsPassword = false;
    QString nickname;
    const QString error = Signer::importCertificate(path, password, &needsPassword, &nickname);
    if (error.isEmpty()) {
        emit certificateImported(nickname);
    } else if (needsPassword) {
        m_pendingImport = path;
        emit certificateImportNeedsPassword();
    } else {
        // A wrong password can be tried again.
        if (!password.isEmpty())
            m_pendingImport = path;
        emit certificateImportFailed(error);
    }
}

void Backend::beginSecretEntry() {
    if (m_secretEntries++ == 0)
        m_secretGuard = std::make_unique<ProtectedMemory>();
}

void Backend::endSecretEntry() {
    if (m_secretEntries > 0 && --m_secretEntries == 0)
        m_secretGuard.reset();
}

void Backend::submitTokenPin(const QString &pin) {
    emit tokenPinResponse(pin, false);
}

void Backend::cancelTokenPin() {
    emit tokenPinResponse({}, true);
}

QStringList Backend::tokenNames() const {
    return Signer::tokenNames();
}

QString Backend::tokenIdentity(const QString &tokenName) const {
    return QString::fromLatin1(Signer::tokenIdentity(tokenName).toHex());
}

QString Backend::tokenPinState(const QString &tokenName) const {
    switch (Signer::tokenPinState(tokenName)) {
    case Signer::PinState::Ok: return QStringLiteral("ok");
    case Signer::PinState::CountLow: return QStringLiteral("low");
    case Signer::PinState::FinalTry: return QStringLiteral("final");
    case Signer::PinState::Locked: return QStringLiteral("locked");
    case Signer::PinState::Unknown: break;
    }
    return QStringLiteral("unknown");
}

QVariantList Backend::signingCertificates() {
    QVariantList available = tokenSigningCertificates({}, {}, {});
    const QVariantList cached = m_settings->value("tokenCertificates").toList();
    for (const QVariant &entry : cached) {
        const QVariantMap cert = entry.toMap();
        const QString id = cert.value("id").toString();
        const QString identity = cert.value("tokenIdentity").toString();
        const QString fingerprint = cert.value("fingerprint").toString();
        const int separator = id.indexOf(QLatin1Char(':'));
        if (separator <= 0 || !isSha256Hex(identity) || !isSha256Hex(fingerprint) ||
            tokenIdentity(id.left(separator)) != identity)
            continue;
        bool ambiguousCache = false;
        for (const QVariant &otherEntry : cached) {
            const QVariantMap other = otherEntry.toMap();
            if (other.value("id").toString() == id &&
                (other.value("tokenIdentity").toString() != identity || other.value("fingerprint").toString() != fingerprint)) {
                ambiguousCache = true;
                break;
            }
        }
        if (ambiguousCache)
            continue;
        bool alreadyPresent = false;
        for (auto it = available.begin(); it != available.end(); ++it) {
            const QVariantMap current = it->toMap();
            if (current.value("id").toString() != id)
                continue;
            alreadyPresent = true;
            if (current.value("fingerprint").toString() != fingerprint ||
                current.value("tokenIdentity").toString() != identity)
                available.erase(it);
            break;
        }
        if (!alreadyPresent)
            available.append(cert);
    }
    return available;
}

QVariantList Backend::mergeCertificates(const QVariantList &existing, const QVariantList &found) const {
    QVariantList merged = existing;
    for (const QVariant &entry : found) {
        const QString id = entry.toMap().value("id").toString();
        bool replaced = false;
        for (QVariant &current : merged) {
            if (current.toMap().value("id").toString() == id) {
                current = entry;
                replaced = true;
                break;
            }
        }
        if (!replaced)
            merged.append(entry);
    }
    return merged;
}

QVariantList Backend::tokenSigningCertificates(const QString &tokenName, const QString &pin, const QString &expectedIdentity) {
    if (!tokenName.isEmpty() && (expectedIdentity.size() != 64 || tokenIdentity(tokenName) != expectedIdentity))
        return {};
    if (!tokenName.isEmpty() && Signer::tokenPinState(tokenName) == Signer::PinState::Locked)
        return {};
    const auto certificates = Signer::certificates(tokenName, pin, QByteArray::fromHex(expectedIdentity.toLatin1()));
    if (!tokenName.isEmpty() && tokenIdentity(tokenName) != expectedIdentity)
        return {};
    QVariantList out;
    for (const Signer::Certificate &cert : certificates) {
        out.append(QVariantMap{
            {"id", cert.nickname},
            {"name", cert.commonName},
            {"organization", cert.organization},
            {"fingerprint", QString::fromLatin1(cert.fingerprint.toHex())},
            {"tokenIdentity", expectedIdentity},
        });
    }
    if (!tokenName.isEmpty()) {
        QVariantList cached = m_settings->value("tokenCertificates").toList();
        for (const QVariant &entry : out) {
            const QVariantMap cert = entry.toMap();
            const QString id = cert.value("id").toString();
            if (!id.startsWith(tokenName + QLatin1Char(':')) || !isSha256Hex(cert.value("fingerprint").toString()))
                continue;
            for (auto it = cached.begin(); it != cached.end();) {
                if (it->toMap().value("id").toString() == id)
                    it = cached.erase(it);
                else
                    ++it;
            }
            cached.append(cert);
        }
        m_settings->setValue("tokenCertificates", cached);
    }
    return out;
}

QString Backend::signatureKey(const QString &name) const {
    return m_settings->value("signatureKey/" + name).toString();
}
