#include "stamper.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QPageSize>
#include <QPainter>
#include <QPdfWriter>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QTransform>

#include <qpdf/Pl_QPDFTokenizer.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFFormFieldObjectHelper.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFPageObjectHelper.hh>
#include <qpdf/QPDFWriter.hh>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <exception>
#include <set>

#include "textlayout.h"

namespace {

QString tr(const char *text) {
    return QCoreApplication::translate("Stamper", text);
}

// Where a page's visible area sits in its own user space, and how it's turned
// for display. Mirrors what poppler shows: the CropBox (clipped to the
// MediaBox), rotated clockwise by /Rotate.
struct Geometry {
    double llx = 0, lly = 0, urx = 0, ury = 0;
    int rotate = 0;

    double width() const { return urx - llx; }
    double height() const { return ury - lly; }
    QSizeF displaySize() const {
        return rotate % 180 ? QSizeF(height(), width()) : QSizeF(width(), height());
    }
};

QPDFObjectHandle::Rectangle rectangle(QPDFObjectHandle box) {
    if (box.isRectangle()) {
        const auto r = box.getArrayAsRectangle();
        return {std::min(r.llx, r.urx), std::min(r.lly, r.ury), std::max(r.llx, r.urx), std::max(r.lly, r.ury)};
    }
    return {0, 0, 612, 792};
}

Geometry geometry(QPDFPageObjectHelper &page) {
    const auto media = rectangle(page.getMediaBox());
    const auto crop = rectangle(page.getCropBox());

    Geometry g;
    g.llx = std::max(media.llx, crop.llx);
    g.lly = std::max(media.lly, crop.lly);
    g.urx = std::min(media.urx, crop.urx);
    g.ury = std::min(media.ury, crop.ury);
    if (g.urx <= g.llx || g.ury <= g.lly) {
        g.llx = media.llx; g.lly = media.lly; g.urx = media.urx; g.ury = media.ury;
    }

    const auto rotate = page.getAttribute("/Rotate", false);
    if (rotate.isInteger()) {
        const int degrees = ((rotate.getIntValueAsInt() % 360) + 360) % 360;
        if (degrees % 90 == 0)
            g.rotate = degrees;
    }
    return g;
}

// The cm matrix taking overlay user space (a page overlayHeight points tall,
// drawn top-down by Qt) onto the source page so that the overlay's top-left is
// the displayed page's top-left. Display (dx, dy) is overlay (ox, H - oy);
// each case undoes the page's clockwise /Rotate.
QTransform placement(const Geometry &g, double overlayHeight) {
    double a, b, c, d, e, f;
    const double h = overlayHeight;
    switch (g.rotate) {
    case 90:  a = 0;  b = 1;  c = -1; d = 0;  e = g.llx + h; f = g.lly;     break;
    case 180: a = -1; b = 0;  c = 0;  d = -1; e = g.urx;     f = g.lly + h; break;
    case 270: a = 0;  b = -1; c = 1;  d = 0;  e = g.urx - h; f = g.ury;     break;
    default:  a = 1;  b = 0;  c = 0;  d = 1;  e = g.llx;     f = g.ury - h; break;
    }
    return QTransform(a, b, c, d, e, f);
}

// Numbers as page content takes them, which is never with an exponent.
std::string operands(const QList<double> &values) {
    QStringList numbers;
    for (double value : values)
        numbers << QString::number(value, 'f', 4);
    return numbers.join(QLatin1Char(' ')).toStdString();
}

QList<Geometry> readGeometry(QPDF &pdf) {
    QList<Geometry> result;
    for (auto &page : QPDFPageDocumentHelper(pdf).getAllPages())
        result.append(geometry(page));
    return result;
}

void openPdf(QPDF &pdf, const QString &path) {
    pdf.setSuppressWarnings(true);
    pdf.processFile(QFile::encodeName(path).constData());
}

QString describe(const std::exception &e) {
    const QString message = QString::fromUtf8(e.what());
    if (message.contains(QLatin1String("password"), Qt::CaseInsensitive))
        return tr("This PDF is password protected.");
    return message;
}

// Adds a form XObject to a page under a name of its own. Resources may be
// shared between pages, so the page gets its own dictionaries first.
std::string addXObject(QPDFPageObjectHelper &page, const std::string &prefix, QPDFObjectHandle form) {
    QPDFObjectHandle pageObject = page.getObjectHandle();
    QPDFObjectHandle resources = pageObject.getKey("/Resources");
    resources = resources.isDictionary() ? resources.shallowCopy() : QPDFObjectHandle::newDictionary();
    QPDFObjectHandle xobjects = resources.getKey("/XObject");
    xobjects = xobjects.isDictionary() ? xobjects.shallowCopy() : QPDFObjectHandle::newDictionary();
    int suffix = 0;
    const std::string name = resources.getUniqueResourceName(prefix, suffix);
    xobjects.replaceKey(name, form);
    resources.replaceKey("/XObject", xobjects);
    pageObject.replaceKey("/Resources", resources);
    return name;
}

// Whether a field's drawing can hide what's below it: filled areas, pictures,
// and drawings within it can, lines and letters can't.
bool isOpaque(QPDFObjectHandle drawing) {
    struct : QPDFObjectHandle::TokenFilter {
        bool found = false;
        void handleToken(const QPDFTokenizer::Token &token) override {
            static const std::set<std::string> opaque{"f", "F", "f*", "B", "B*", "b", "b*", "sh", "BI", "Do"};
            found = found || (token.isWord() && opaque.contains(token.getValue()));
        }
    } operators;
    Pl_QPDFTokenizer tokens("field", &operators);
    return drawing.pipeStreamData(&tokens, 0, qpdf_dl_specialized, true) && operators.found;
}

// Whether a stamp draws anything in an area of the displayed page. The empty
// corners of a signature often reach into the next field.
bool marks(const Stamp &stamp, const QRectF &area) {
    if (stamp.image.isNull())
        return area.intersects({stamp.rect.topLeft(), TextLayout::size(stamp.text, stamp.fontSize)});
    const QTransform toImage = QTransform::fromTranslate(-stamp.rect.x(), -stamp.rect.y()) *
        QTransform::fromScale(stamp.image.width() / stamp.rect.width(), stamp.image.height() / stamp.rect.height());
    const QRect pixels = toImage.mapRect(area).toAlignedRect().intersected(stamp.image.rect());
    for (int y = pixels.top(); y <= pixels.bottom(); ++y)
        for (int x = pixels.left(); x <= pixels.right(); ++x)
            if (qAlpha(stamp.image.pixel(x, y)))
                return true;
    return false;
}

struct LoweredField {
    std::string content;
    bool removed = false;
};

LoweredField lowerField(QPDF &pdf, QPDFPageObjectHelper &page, int rotate, QPDFAnnotationObjectHelper &widget,
                        const QRectF &area, bool shared) {
    QPDFObjectHandle field = widget.getObjectHandle();
    QPDFObjectHandle drawing = widget.getAppearanceStream("/N");
    const QPDFObjectHandle redraw = pdf.getRoot().getKey("/AcroForm").getKeyIfDict("/NeedAppearances");
    if (!drawing.isStream() ||
        (redraw.isBool() && redraw.getBoolValue() && QPDFFormFieldObjectHelper(field).getFieldType() != "/Sig")) {
        // The viewer draws the value itself. Removing a shared background
        // here would take it off other pages too.
        if (shared)
            return {};
        QPDFObjectHandle look = field.getKey("/MK");
        const QPDFObjectHandle background = look.getKeyIfDict("/BG");
        const int colors = background.isArray() ? background.getArrayNItems() : 0;
        if (colors != 1 && colors != 3 && colors != 4)
            return {};
        std::string content = "q ";
        for (const QPDFObjectHandle &color : background.getArrayAsVector()) {
            if (!color.isNumber())
                return {};
            content += color.unparseResolved() + " ";
        }
        look = look.shallowCopy();
        look.removeKey("/BG");
        field.replaceKey("/MK", look);
        return {content + (colors == 1 ? "g " : colors == 3 ? "rg " : "k ") +
                operands({area.x(), area.y(), area.width(), area.height()}) + " re f Q\n"};
    }
    if (!isOpaque(drawing))
        return {};

    // Only this page lets go of the field. Others may show it too, and it stays
    // in the form with its value.
    QPDFObjectHandle pageObject = page.getObjectHandle();
    QPDFObjectHandle others = QPDFObjectHandle::newArray();
    for (const QPDFObjectHandle &annotation : pageObject.getKey("/Annots").getArrayAsVector())
        if (!annotation.isSameObjectAs(field))
            others.appendItem(annotation);
    const std::string content = widget.getPageContentForAppearance(addXObject(page, "/FieldFx", drawing), rotate);
    if (!content.empty())
        pageObject.replaceKey("/Annots", others);
    return {content, !content.empty()};
}

// Viewers draw form fields on top of the page, so one with a background would
// hide the stamps placed over it. Draws those fields into the page instead, and
// returns the content for that, to go below the stamps.
std::string lowerFields(QPDF &pdf, QPDFPageObjectHelper &page, int rotate, const QTransform &toDisplay,
                        const QList<Stamp> &stamps, const QMap<QPDFObjGen, int> &widgetUses) {
    std::string content;
    QList<QRectF> staying;
    for (QPDFAnnotationObjectHelper &annotation : page.getAnnotations()) {
        if (annotation.getFlags() & (an_invisible | an_hidden | an_no_view))
            continue;
        const QPDFObjectHandle object = annotation.getObjectHandle();
        const auto r = annotation.getRect();
        const QRectF area = QRectF(QPointF(r.llx, r.lly), QPointF(r.urx, r.ury)).normalized();
        const QRectF shown = toDisplay.mapRect(area);

        // What stays on top of the page would cover a field that was over it,
        // so that field stays as well. Neighbors often overlap by a hair, which
        // doesn't count. A field on a layer stays too, as the layer may be hidden.
        const bool widget = annotation.getSubtype() == "/Widget";
        bool lower = widget && !object.hasKey("/OC");
        lower = lower && std::any_of(stamps.begin(), stamps.end(), [&](const Stamp &stamp) { return marks(stamp, shown); });
        lower = lower && std::none_of(staying.begin(), staying.end(), [&](const QRectF &other) {
            return other.intersects(area.adjusted(2, 2, -2, -2));
        });
        if (lower) {
            const auto field = lowerField(pdf, page, rotate, annotation, area, widgetUses.value(object.getObjGen()) > 1);
            content += field.content;
            if (field.removed)
                continue;
        }
        if (widget || !annotation.getAppearanceDictionary().isNull())
            staying << area;
    }
    return content;
}

// Draws the stamps into a fresh PDF, one page per stamped source page, sized
// to that page's displayed size. QPdfWriter at 72 DPI makes painter units
// PDF points. Returns the source page index of each overlay page.
QList<int> writeOverlay(const QString &path, const QList<Geometry> &pages, const QList<Stamp> &stamps) {
    QMap<int, QList<Stamp>> byPage;
    for (const Stamp &stamp : stamps)
        if (stamp.page >= 0 && stamp.page < pages.size())
            byPage[stamp.page].append(stamp);
    if (byPage.isEmpty())
        return {};

    // Page sizes are rounded up to whole points (QPageSize keeps points as
    // integers); the placement reads the overlay's real height back, so the
    // extra fraction just hangs off the bottom, outside the page.
    auto pageSize = [&](int page) {
        const QSizeF size = pages.at(page).displaySize();
        return QPageSize(QSizeF(std::ceil(size.width()), std::ceil(size.height())), QPageSize::Point,
                         QString(), QPageSize::ExactMatch);
    };

    QPdfWriter writer(path);
    writer.setResolution(72);
    writer.setPageMargins(QMarginsF(0, 0, 0, 0));
    writer.setPageSize(pageSize(byPage.firstKey()));
    writer.setCreator(QStringLiteral("Signed"));

    QPainter painter(&writer);
    if (!painter.isActive())
        throw std::runtime_error(tr("Could not write the signature overlay.").toStdString());
    painter.setRenderHint(QPainter::LosslessImageRendering);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);

    QList<int> order;
    for (auto it = byPage.cbegin(); it != byPage.cend(); ++it) {
        if (!order.isEmpty()) {
            writer.setPageSize(pageSize(it.key()));
            if (!writer.newPage())
                throw std::runtime_error(tr("Could not add a page to the signature overlay.").toStdString());
        }
        order.append(it.key());
        for (const Stamp &stamp : it.value()) {
            if (!stamp.image.isNull())
                painter.drawImage(stamp.rect, stamp.image);
            else if (!stamp.text.isEmpty())
                TextLayout::paint(painter, stamp.rect.topLeft(), stamp.text, stamp.fontSize);
        }
    }
    painter.end();
    return order;
}

}

namespace Stamper {

QList<QSizeF> pageSizes(const QString &source, QString *error) {
    try {
        QPDF pdf;
        openPdf(pdf, source);
        QList<QSizeF> sizes;
        for (const Geometry &g : readGeometry(pdf))
            sizes.append(g.displaySize());
        return sizes;
    } catch (const std::exception &e) {
        if (error)
            *error = describe(e);
        return {};
    }
}

Result stamp(const QString &source, const QString &target, const QList<Stamp> &stamps) {
    Result result;
    const QFileInfo targetInfo(target);
    QTemporaryDir work;
    if (!work.isValid())
        return {tr("Could not create a temporary directory."), {}};

    // The finished file is written beside the target and renamed over it, so a
    // failure never leaves a half-written or clobbered file behind.
    QTemporaryFile output(targetInfo.absoluteDir().filePath(QStringLiteral(".%1.XXXXXX").arg(targetInfo.fileName())));
    if (!output.open())
        return {tr("Can't write to %1.").arg(targetInfo.absolutePath()), {}};
    output.close();

    try {
        QPDF pdf;
        openPdf(pdf, source);
        pdf.pushInheritedAttributesToPage();
        auto pages = QPDFPageDocumentHelper(pdf).getAllPages();
        QList<Geometry> geometries;
        QMap<QPDFObjGen, int> widgetUses;
        for (auto &page : pages) {
            geometries.append(geometry(page));
            for (auto &widget : page.getAnnotations("/Widget"))
                ++widgetUses[widget.getObjectHandle().getObjGen()];
        }

        const QString overlayPath = work.filePath(QStringLiteral("overlay.pdf"));
        const QList<int> order = writeOverlay(overlayPath, geometries, stamps);

        QPDF overlay;
        if (!order.isEmpty())
            openPdf(overlay, overlayPath);
        auto overlayPages = order.isEmpty() ? std::vector<QPDFPageObjectHelper>()
                                            : QPDFPageDocumentHelper(overlay).getAllPages();

        for (int i = 0; i < order.size(); ++i) {
            const int index = order.at(i);
            QPDFPageObjectHelper &page = pages.at(index);
            QPDFPageObjectHelper &overlayPage = overlayPages.at(i);
            const double overlayHeight = rectangle(overlayPage.getMediaBox()).ury - rectangle(overlayPage.getMediaBox()).lly;

            const QTransform toPage = placement(geometries.at(index), overlayHeight);
            // The overlay goes from the bottom up, and the displayed page from the top down.
            const QTransform toDisplay = (QTransform(1, 0, 0, -1, 0, overlayHeight) * toPage).inverted();

            QList<Stamp> here;
            for (const Stamp &stamp : stamps)
                if (stamp.page == index)
                    here << stamp;
            const std::string fields = lowerFields(pdf, page, geometries.at(index).rotate, toDisplay, here, widgetUses);
            const std::string name = addXObject(page, "/SigFx", pdf.copyForeignObject(overlayPage.getFormXObjectForPage(false)));

            // Wrapping the original content in q … Q means a page that leaves
            // the graphics state changed can't move or skew the overlay.
            page.addPageContents(QPDFObjectHandle::newStream(&pdf, "q\n"), true);
            const std::string matrix = operands({toPage.m11(), toPage.m12(), toPage.m21(), toPage.m22(), toPage.dx(), toPage.dy()});
            page.addPageContents(QPDFObjectHandle::newStream(&pdf, "\nQ\n" + fields + "q " + matrix + " cm " + name + " Do Q\n"), false);
        }

        QPDFWriter writer(pdf, QFile::encodeName(output.fileName()).constData());
        writer.write();

        if (pdf.anyWarnings())
            result.warning = tr("The original PDF had problems that were repaired in the signed copy.");
    } catch (const std::exception &e) {
        QFile::remove(output.fileName());
        return {describe(e), {}};
    }

    if (std::rename(QFile::encodeName(output.fileName()).constData(), QFile::encodeName(target).constData()) != 0) {
        QFile::remove(output.fileName());
        return {tr("Could not save %1.").arg(targetInfo.fileName()), {}};
    }
    output.setAutoRemove(false);
    QFile(target).setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                 QFileDevice::ReadGroup | QFileDevice::ReadOther);
    return result;
}

}
