#include "backend.h"

#include <QDate>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLocale>
#include <QSet>
#include <QTemporaryFile>

#include <sys/stat.h>

#include <poppler-qt6.h>

#include "atomicfile.h"
#include "filepicker.h"
#include "pageprovider.h"
#include "signer.h"
#include "stamper.h"

namespace {

constexpr qreal DefaultSignatureWidth = 108;  // an inch and a half
constexpr qreal DefaultTextSize = 12;

bool samePath(const QString &a, const QString &b) {
    const QFileInfo left(a), right(b);
    if (left.exists() && right.exists())
        return left.canonicalFilePath() == right.canonicalFilePath();
    return left.absoluteFilePath() == right.absoluteFilePath();
}

struct FileId {
    dev_t dev = 0;
    ino_t ino = 0;
    bool valid = false;
    bool operator==(const FileId &other) const = default;
};

FileId fileId(const QString &path) {
    struct stat st {};
    if (::stat(QFile::encodeName(path).constData(), &st) != 0)
        return {};
    return {st.st_dev, st.st_ino, true};
}

bool copyFileContents(QFile &in, QFile &out) {
    char buffer[65536];
    while (true) {
        const qint64 n = in.read(buffer, sizeof(buffer));
        if (n < 0)
            return false;
        if (n == 0)
            return in.error() == QFileDevice::NoError;
        qint64 written = 0;
        while (written < n) {
            const qint64 w = out.write(buffer + written, n - written);
            if (w <= 0)
                return false;
            written += w;
        }
    }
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
    if (m_picker)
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
    m_signatureNames.clear();
    m_items.setPageSizes(sizes);
    m_savedItems.clear();
    m_settings->setValue("folder", QFileInfo(m_path).absolutePath());
    setNotice({});
    emit generationChanged();
    emit documentChanged();
    emit dirtyChanged();
    return true;
}

void Backend::save() {
    if (!hasDocument() || !m_picker)
        return;
    const QFileInfo source(m_path);
    m_picker->savePdf(QUrl::fromLocalFile(source.absoluteDir().filePath(source.completeBaseName() + "-signed.pdf")));
}

bool Backend::saveTo(const QString &target) {
    if (!hasDocument() || target.isEmpty())
        return false;

    const FileId sourceBefore = fileId(m_path);
    const FileId targetBefore = fileId(target);
    const bool sameBefore = samePath(target, m_path) || (targetBefore.valid && targetBefore == sourceBefore);
    const QList<Item> items = m_items.items();
    const QList<Stamp> stamps = m_items.stamps();
    const QString destination = AtomicFile::resolveTarget(target);

    if (stamps.isEmpty()) {
        // Nothing new to stamp: avoid rewriting the PDF through qpdf, which
        // would invalidate any existing digital seal on the source file.
        if (!QFileInfo(m_path).isFile()) {
            setNotice(tr("Couldn't save: %1").arg(tr("Can't find %1.").arg(QFileInfo(m_path).fileName())));
            return false;
        }
        if (!sameBefore) {
            QFile in(m_path);
            if (!in.open(QIODevice::ReadOnly)) {
                setNotice(tr("Couldn't save: %1").arg(tr("Can't read %1: %2").arg(QFileInfo(m_path).fileName(), in.errorString())));
                return false;
            }
            QTemporaryFile copy(AtomicFile::siblingTempPattern(destination));
            if (!copy.open()) {
                setNotice(tr("Couldn't save: %1").arg(tr("Can't write to %1.").arg(QFileInfo(destination).absolutePath())));
                return false;
            }
            const QString copyPath = copy.fileName();
            const bool copied = copyFileContents(in, copy) && copy.flush();
            copy.close();
            if (!copied || copy.error() != QFileDevice::NoError) {
                setNotice(tr("Couldn't save: %1").arg(tr("Could not save %1.").arg(QFileInfo(destination).fileName())));
                return false;
            }
            if (!AtomicFile::replace(copyPath, destination)) {
                copy.setAutoRemove(false);
                setNotice(tr("Couldn't save: %1").arg(tr("Could not save %1.").arg(QFileInfo(destination).fileName())));
                return false;
            }
            copy.setAutoRemove(false);
        }

        m_savedItems = items;
        emit dirtyChanged();
        emit saved();
        setNotice(tr("Saved %1").arg(QFileInfo(target).fileName()));
        return true;
    }

    // The cryptographic layer is opt-in: only a signature someone gave a
    // certificate signs the copy, one pass per distinct certificate. Collect
    // the bound keys before a possible in-place reload clears m_items and
    // m_signatureNames.
    QSet<QString> boundKeys;
    for (const Item &item : items) {
        if (item.kind != Item::Signature)
            continue;
        const QString key = m_settings->value(QStringLiteral("signatureKey/") + m_signatureNames.value(item.imageId)).toString();
        if (!key.isEmpty())
            boundKeys.insert(key);
    }

    // When replacing the original in place with a digital seal, stage both
    // stamping and every seal pass onto a sibling temp file first so a failed
    // or cancelled seal never overwrites the original or clears placed items.
    const bool stageInPlace = sameBefore && !boundKeys.isEmpty();
    QTemporaryFile staged;
    QString writeTarget = target;
    if (stageInPlace) {
        staged.setFileTemplate(AtomicFile::siblingTempPattern(destination));
        if (!staged.open()) {
            setNotice(tr("Couldn't save: %1").arg(tr("Can't write to %1.").arg(QFileInfo(destination).absolutePath())));
            return false;
        }
        writeTarget = staged.fileName();
        staged.close();
    }

    const Stamper::Result result = Stamper::stamp(m_path, writeTarget, stamps);
    if (!result.error.isEmpty()) {
        setNotice(tr("Couldn't save: %1").arg(result.error));
        return false;
    }

    const QList<Signer::Certificate> available = boundKeys.isEmpty() ? QList<Signer::Certificate>() : Signer::certificates();
    QString failure;
    bool cancelled = false;
    QStringList signedWith;
    if (!boundKeys.isEmpty()) {
        QStringList ids = boundKeys.values();
        ids.sort();
        for (const QString &id : ids) {
            QString description = id;
            for (const Signer::Certificate &cert : available) {
                if (cert.nickname != id)
                    continue;
                description = cert.commonName.isEmpty() ? cert.nickname : cert.commonName;
                break;
            }
            const Signer::Result outcome = Signer::sign(writeTarget, id);
            if (!outcome.ok) {
                failure = outcome.error;
                cancelled = outcome.cancelled;
                break;
            }
            signedWith.append(description);
        }
    }

    if (stageInPlace) {
        if (cancelled || !failure.isEmpty()) {
            setNotice(tr("Couldn't save: %1").arg(failure));
            return false;
        }
        if (!AtomicFile::replace(writeTarget, destination)) {
            staged.setAutoRemove(false);
            setNotice(tr("Couldn't save: %1").arg(tr("Could not save %1.").arg(QFileInfo(destination).fileName())));
            return false;
        }
        staged.setAutoRemove(false);
    }

    const FileId sourceAfter = fileId(m_path);
    const bool replacedSource = sameBefore && (!sourceBefore.valid || !sourceAfter.valid || sourceAfter != sourceBefore);

    if (replacedSource) {
        // The placed items are now baked into the open file on disk: clear
        // them and reload the rendered pages so they aren't drawn or stamped twice.
        const QList<QSizeF> sizes = Stamper::pageSizes(m_path);
        if (!sizes.isEmpty()) {
            m_pageSizes = sizes;
            m_items.setPageSizes(sizes);
        }
        m_savedItems.clear();
        m_signatureNames.clear();
        m_items.clear();
        ++m_generation;
        if (m_pages)
            m_pages->setDocument(m_path, m_generation);
        emit generationChanged();
        emit dirtyChanged();
    } else {
        m_savedItems = items;
        emit dirtyChanged();
    }
    emit saved();

    // A failure outranks a partial success: a copy missing one of its
    // certificates must say so.
    if (cancelled)
        setNotice(tr("Saved %1, but signing was cancelled.").arg(QFileInfo(target).fileName()));
    else if (!failure.isEmpty())
        setNotice(tr("Saved %1, but signing failed: %2").arg(QFileInfo(target).fileName(), failure));
    else if (!signedWith.isEmpty())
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
                                         QRectF(centerX - width / 2, centerY - height / 2, width, height));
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
    if (m_picker)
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

QString Backend::saveSignature(const QString &name, const QString &organization, const QString &certId) {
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

    const QString error = m_signatures->add(name, m_preview);
    if (!error.isEmpty()) {
        if (certId == QLatin1String("new"))
            Signer::removeCertificate(bound);
        return error;
    }
    // A replaced signature should start at its new natural size.
    m_settings->remove("signatureWidth/" + name.trimmed());
    if (bound.isEmpty())
        m_settings->remove("signatureKey/" + name.trimmed());
    else
        m_settings->setValue("signatureKey/" + name.trimmed(), bound);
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
    emit lastSignatureChanged();
}

void Backend::importCertificate() {
    if (m_picker)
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

QVariantList Backend::signingCertificates() const {
    QVariantList out;
    for (const Signer::Certificate &cert : Signer::certificates())
        out.append(QVariantMap{
            {"id", cert.nickname},
            {"name", cert.commonName},
            {"organization", cert.organization},
        });
    return out;
}

QString Backend::signatureKey(const QString &name) const {
    return m_settings->value("signatureKey/" + name).toString();
}
