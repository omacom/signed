#include <pk11pub.h>

#include "backend.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QProcess>
#include <QSettings>
#include <QTemporaryDir>
#include <poppler-form.h>
#include <poppler-qt6.h>

#include <memory>

namespace {

bool tokenLoggedOut() {
    const std::unique_ptr<PK11SlotList, decltype(&PK11_FreeSlotList)> tokenSlots(
        PK11_GetAllTokens(CKM_INVALID_MECHANISM, PR_FALSE, PR_FALSE, nullptr), PK11_FreeSlotList);
    if (!tokenSlots)
        return false;
    for (auto *entry = tokenSlots->head; entry; entry = entry->next) {
        const char *name = PK11_GetTokenName(entry->slot);
        if (name && QByteArrayView(name) == "SignedTest")
            return !PK11_IsLoggedIn(entry->slot, nullptr);
    }
    return false;
}

}

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    if (argc != 4 || qEnvironmentVariableIsEmpty("SOFTHSM2_CONF"))
        return 2;
    const QString input = QString::fromLocal8Bit(argv[1]);
    const QString output = QString::fromLocal8Bit(argv[2]);
    const QString mode = QString::fromLocal8Bit(argv[3]);
    QTemporaryDir settingsDir;
    if (!settingsDir.isValid())
        return 3;
    QSettings settings(qEnvironmentVariable("XDG_CONFIG_HOME") + QStringLiteral("/token-test.ini"), QSettings::IniFormat);
    SignatureLibrary library(settingsDir.filePath("images"));
    Backend backend(nullptr, nullptr, &library, &settings);
    if (!backend.openUrl(QUrl::fromLocalFile(input)))
        return 4;
    const QString identity = backend.tokenIdentity(QStringLiteral("SignedTest"));
    if (identity.size() != 64)
        return 5;
    const auto certificates = mode == QLatin1String("cached")
        ? backend.signingCertificates()
        : backend.tokenSigningCertificates(QStringLiteral("SignedTest"), QStringLiteral("123456"), identity);
    if (certificates.size() != 1 || !tokenLoggedOut())
        return 6;
    // A correct login resets the failure counters; nothing reports a warning on a healthy token.
    if (backend.tokenPinState(QStringLiteral("SignedTest")) != QLatin1String("ok"))
        return 16;
    if (mode == QLatin1String("warning")) {
        // SoftHSM reports "count low" after a failed login and clears it on a good one; it
        // never reaches final-try or locked, which only real tokens do.
        if (!backend.tokenSigningCertificates(QStringLiteral("SignedTest"), QStringLiteral("000000"), identity).isEmpty() ||
            backend.tokenPinState(QStringLiteral("SignedTest")) != QLatin1String("low"))
            return 17;
        if (backend.tokenSigningCertificates(QStringLiteral("SignedTest"), QStringLiteral("123456"), identity).size() != 1 ||
            backend.tokenPinState(QStringLiteral("SignedTest")) != QLatin1String("ok"))
            return 18;
        if (backend.tokenPinState(QStringLiteral("NoSuchToken")) != QLatin1String("unknown"))
            return 19;
        return 0;
    }
    const auto certificate = certificates.at(0).toMap();
    if (backend.placeSignedText(0, 100, 100, QStringLiteral("Approved test"),
                                certificate.value("id").toString(), identity,
                                certificate.value("fingerprint").toString()) < 0)
        return 7;
    int prompts = 0;
    bool replacementFailed = false;
    QObject::connect(&backend, &Backend::tokenPinRequested, &backend, [&](const QString &) {
        ++prompts;
        if (mode == QLatin1String("cancel")) {
            backend.cancelTokenPin();
            return;
        }
        if (mode == QLatin1String("replace-cert")) {
            const QString base = QFileInfo(qEnvironmentVariable("SOFTHSM2_CONF")).absolutePath();
            const QStringList prefix{"--module", qEnvironmentVariable("SIGNED_SOFTHSM_MODULE"), "--token-label", "SignedTest", "--login", "--pin", "123456"};
            const auto run = [&](const QStringList &args) {
                QProcess process;
                process.start(QStringLiteral("pkcs11-tool"), prefix + args);
                return process.waitForFinished(10000) && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
            };
            if (!run({"--delete-object", "--type", "cert", "--id", "01"}) ||
                !run({"--delete-object", "--type", "privkey", "--id", "01"}) ||
                !run({"--write-object", QDir(base).filePath("newkey.der"), "--type", "privkey", "--id", "01", "--label", "SignedTest", "--always-auth"}) ||
                !run({"--write-object", QDir(base).filePath("newcert.der"), "--type", "cert", "--id", "01", "--label", "SignedTest"})) {
                replacementFailed = true;
                backend.cancelTokenPin();
                return;
            }
        }
        if (mode == QLatin1String("replace")) {
            const auto run = [](const QStringList &args) {
                QProcess process;
                process.start(QStringLiteral("softhsm2-util"), args);
                return process.waitForFinished(10000) && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
            };
            if (!run({"--delete-token", "--token", "SignedTest"}) ||
                !run({"--init-token", "--free", "--label", "SignedTest", "--so-pin", "12345678", "--pin", "123456"})) {
                replacementFailed = true;
                backend.cancelTokenPin();
                return;
            }
        }
        if (mode == QLatin1String("empty"))
            backend.submitTokenPin({});
        else
            backend.submitTokenPin(mode == QLatin1String("wrong") ? QStringLiteral("000000") : QStringLiteral("123456"));
    });
    bool saved = backend.saveTo(output);
    if (prompts != 1 || replacementFailed || (mode != QLatin1String("replace") && !tokenLoggedOut()))
        return 8;
    if (mode == QLatin1String("repeat")) {
        if (!saved)
            return 9;
        saved = backend.saveTo(output);
        if (prompts != 2 || !tokenLoggedOut())
            return 8;
    }
    if (mode == QLatin1String("good") || mode == QLatin1String("cached") || mode == QLatin1String("repeat")) {
        auto document = Poppler::Document::load(output);
        if (!saved || !document)
            return 9;
        const auto signatures = document->signatures();
        if (signatures.size() != 1)
            return 9;
        const auto &signature = signatures.at(0);
        const auto result = signature->validateAsync(Poppler::FormFieldSignature::ValidateOptions());
        signature->validateResult();
        if (result.first.signatureStatus() != Poppler::SignatureValidationInfo::SignatureValid ||
            !result.first.signsTotalDocument())
            return 10;
        return 0;
    }
    if (saved || !backend.dirty())
        return 11;
    if (mode == QLatin1String("cancel") && !backend.notice().contains(QStringLiteral("cancelled")))
        return 12;
    if ((mode == QLatin1String("wrong") || mode == QLatin1String("empty")) &&
        !backend.notice().contains(QStringLiteral("Signing failed")))
        return 13;
    if (mode == QLatin1String("replace") && !backend.notice().contains(QStringLiteral("identity changed")))
        return 14;
    if (mode == QLatin1String("replace-cert") && !backend.notice().contains(QStringLiteral("Signing failed")))
        return 15;
    return 0;
}
