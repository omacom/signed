#pragma once

#include <memory>

#include <QHash>
#include <QImage>
#include <QList>
#include <QObject>
#include <QSettings>
#include <QSizeF>
#include <QUrl>

#include "items.h"
#include "protectedmemory.h"
#include "signatures.h"
#include "signer.h"

class FilePicker;
class PageProvider;

class Backend : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool hasDocument READ hasDocument NOTIFY documentChanged)
    Q_PROPERTY(QString fileName READ fileName NOTIFY documentChanged)
    Q_PROPERTY(int pageCount READ pageCount NOTIFY documentChanged)
    Q_PROPERTY(int generation READ generation NOTIFY documentChanged)
    Q_PROPERTY(qreal widestPage READ widestPage NOTIFY documentChanged)
    Q_PROPERTY(bool dirty READ dirty NOTIFY dirtyChanged)
    Q_PROPERTY(QString notice READ notice NOTIFY noticeChanged)
    Q_PROPERTY(ItemModel *items READ items CONSTANT)
    Q_PROPERTY(SignatureLibrary *signatures READ signatures CONSTANT)
    Q_PROPERTY(QString lastSignature READ lastSignature NOTIFY lastSignatureChanged)
    Q_PROPERTY(int previewRevision READ previewRevision NOTIFY previewChanged)
    Q_PROPERTY(bool previewEmpty READ previewEmpty NOTIFY previewChanged)
    Q_PROPERTY(QString previewName READ previewName NOTIFY previewChanged)

public:
    Backend(FilePicker *picker, PageProvider *pages, SignatureLibrary *signatures,
            QSettings *settings, QObject *parent = nullptr);

    bool hasDocument() const { return !m_path.isEmpty(); }
    QString fileName() const;
    QString path() const { return m_path; }
    int pageCount() const { return m_pageSizes.size(); }
    int generation() const { return m_generation; }
    qreal widestPage() const;
    bool dirty() const { return m_items.items() != m_savedItems; }
    QString notice() const { return m_notice; }
    ItemModel *items() { return &m_items; }
    SignatureLibrary *signatures() const { return m_signatures; }
    QString lastSignature() const;
    int previewRevision() const { return m_previewRevision; }
    bool previewEmpty() const { return m_preview.isNull(); }
    QString previewName() const { return m_previewName; }
    QImage previewImage(const QString &which) const;

    Q_INVOKABLE qreal pageWidth(int page) const;
    Q_INVOKABLE qreal pageHeight(int page) const;

    Q_INVOKABLE void open();
    Q_INVOKABLE bool openUrl(const QUrl &url);
    Q_INVOKABLE void save();
    // Writes the signed copy; public so tests can save without a dialog.
    bool saveTo(const QString &target);

    // Placement takes the center point (or, for text starting at the mouse,
    // the left edge's midpoint); returns the new item's row.
    Q_INVOKABLE int placeSignature(const QString &name, int page, qreal centerX, qreal centerY);
    Q_INVOKABLE int placeText(int page, qreal x, qreal centerY, const QString &text, bool fromLeft = false);
    Q_INVOKABLE int placeSignedText(int page, qreal x, qreal centerY, const QString &text, const QString &certificateId,
                                    const QString &tokenIdentity = {}, const QString &certificateFingerprint = {});
    Q_INVOKABLE QString today() const { return currentDate(); }
    static QString currentDate();
    Q_INVOKABLE void rememberSize(int row);

    Q_INVOKABLE void chooseSignatureImage();
    Q_INVOKABLE void setPreviewThreshold(qreal threshold);
    // Saving a signature can bind a certificate: an existing one by id, or
    // "new" for a fresh self-signed one (Common Name = name, Organization =
    // organization). No id means no certificate, and an unsigned copy.
    Q_INVOKABLE QString saveSignature(const QString &name, const QString &organization = {}, const QString &certId = {},
                                      const QString &tokenIdentity = {}, const QString &certificateFingerprint = {});
    Q_INVOKABLE void removeSignature(const QString &name);
    Q_INVOKABLE void clearNotice();

    // The signing certificates of the app's NSS database: [{id, name, organization}].
    Q_INVOKABLE QVariantList signingCertificates();
    Q_INVOKABLE QStringList tokenNames() const;
    Q_INVOKABLE QString tokenIdentity(const QString &tokenName) const;
    // "ok", "low" (few tries left), "final" (one try left), "locked" or "unknown".
    Q_INVOKABLE QString tokenPinState(const QString &tokenName) const;
    // The certificates already listed plus newly found ones. A found one
    // replaces a listed one with the same id; nothing listed is dropped, so a
    // failed token unlock never empties the list.
    Q_INVOKABLE QVariantList mergeCertificates(const QVariantList &existing, const QVariantList &found) const;
    Q_INVOKABLE QVariantList tokenSigningCertificates(const QString &tokenName, const QString &pin, const QString &expectedIdentity);
    // Called by every dialog that takes a PIN or password, for as long as it
    // is on screen: the process is non-dumpable meanwhile, so the typed secret
    // is out of reach from the first keystroke, not only once Signer has it.
    // Counted, so overlapping dialogs are fine. No file chooser opens while
    // one is on screen (a non-dumpable process hides what the portal needs).
    Q_INVOKABLE void beginSecretEntry();
    Q_INVOKABLE void endSecretEntry();
    Q_INVOKABLE bool secretEntryActive() const { return m_secretEntries > 0; }
    Q_INVOKABLE void submitTokenPin(const QString &pin);
    Q_INVOKABLE void cancelTokenPin();
    // The certificate bound to a saved signature, or "".
    Q_INVOKABLE QString signatureKey(const QString &name) const;

    // Importing an existing certificate from a .p12/.pfx file: importCertificate()
    // opens the file picker; when the file is password-protected,
    // certImportNeedsPassword() asks for it and importCertificatePassword() retries.
    Q_INVOKABLE void importCertificate();
    Q_INVOKABLE void importCertificatePassword(const QString &password);
    Q_INVOKABLE void cancelImport();

    Q_INVOKABLE bool loadSignatureImage(const QString &path);

signals:
    void documentChanged();
    void dirtyChanged();
    void noticeChanged();
    void lastSignatureChanged();
    void previewChanged();
    void signatureImageReady();
    void certificateImportNeedsPassword();
    void certificateImported(QString nickname);
    void certificateImportFailed(QString message);
    void tokenPinRequested(QString tokenName);
    void tokenPinResponse(QString pin, bool cancelled);
    void saved();

private:
    void setNotice(const QString &notice);
    void updatePreview();
    void import(const QString &path, const QString &password);
    qreal textSize() const;

    FilePicker *m_picker;
    PageProvider *m_pages;
    SignatureLibrary *m_signatures;
    QSettings *m_settings;
    ItemModel m_items;
    QHash<int, QString> m_signatureNames;  // image id → the signature it came from

    QString m_path;
    QList<QSizeF> m_pageSizes;
    int m_generation = 0;
    QList<Item> m_savedItems;  // what the last signed copy holds; compared, so undoing back to it is clean
    QString m_notice;

    QImage m_previewSource;
    QImage m_preview;
    QString m_previewName;
    qreal m_previewThreshold = .25;
    int m_previewRevision = 0;
    QString m_pendingImport;
    int m_secretEntries = 0;
    std::unique_ptr<ProtectedMemory> m_secretGuard;
};
