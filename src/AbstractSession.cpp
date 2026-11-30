// SPDX-FileCopyrightText: 2023 Aleix Pol Gonzalez <aleix.pol_gonzalez@mercedes-benz.com>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "AbstractSession.h"
#include <unistd.h>

#include <QBuffer>
#include <QClipboard>
#include <QGuiApplication>
#include <QImage>
#include <QMimeData>
#include <QMouseEvent>
#include <QScreen>
#include <QWheelEvent>

#include <limits>

#include <KSystemClipboard>

#include "Clipboard.h"
#include "krdp_logging.h"

using namespace Qt::StringLiterals;

namespace KRdp
{

class KRDP_NO_EXPORT AbstractSession::Private
{
public:
    std::optional<int> activeStream;
    std::optional<VirtualMonitor> virtualMonitor;
    QList<RdpMonitor> requestedMonitors;
    QList<PipeWireStreamTarget> streams;
    bool started = false;
    QSize size;
    QSize logicalSize;
    quint32 nodeId = 0;
    int pipeWireFd = -1;
    quint64 objectSerial = quint64(-1);

    QMetaObject::Connection clipboardConnection;
};

AbstractSession::AbstractSession()
    : QObject()
    , d(std::make_unique<Private>())
{
    d->clipboardConnection = connect(KSystemClipboard::instance(), &KSystemClipboard::changed, this, [this](auto mode) {
        if (mode != QClipboard::Clipboard) {
            return;
        }
        if (KSystemClipboard::instance()->ownsClipboard()) {
            return;
        }

        auto data = KSystemClipboard::instance()->mimeData(mode);
        if (!data) {
            return;
        }

        // Only inspect known safe targets (text and standard raster image MIME types);
        // probing arbitrary MIME payloads can block on Wayland/XWayland targets (SAVE_TARGETS).
        constexpr uint64_t MaxDecodedImageBytes = 64ull * 1024ull * 1024ull;
        constexpr int MaxImageDimension = 16384;

        const QStringList formats = data->formats();
        const QString text = data->hasText() ? data->text() : QString();

        QByteArray pngBytes;
        QImage image;
        if (formats.contains(u"image/png"_s)) {
            const QByteArray raw = data->data(u"image/png"_s);
            QImage decoded = Clipboard::decodeImageSafely(raw, "PNG");
            if (!decoded.isNull()) {
                pngBytes = raw;
                image = std::move(decoded);
            }
        }
        if (image.isNull() && formats.contains(u"image/bmp"_s)) {
            image = Clipboard::decodeImageSafely(data->data(u"image/bmp"_s), "BMP");
        }
        if (image.isNull() && formats.contains(u"image/jpeg"_s)) {
            image = Clipboard::decodeImageSafely(data->data(u"image/jpeg"_s), "JPEG");
        }
        if (image.isNull() && data->hasImage()) {
            const QImage candidate = qvariant_cast<QImage>(data->imageData());
            if (!candidate.isNull() && candidate.width() > 0 && candidate.height() > 0 && candidate.width() <= MaxImageDimension
                && candidate.height() <= MaxImageDimension
                && static_cast<uint64_t>(candidate.width()) * static_cast<uint64_t>(candidate.height()) * 4ull <= MaxDecodedImageBytes
                && static_cast<uint64_t>(candidate.sizeInBytes()) <= MaxDecodedImageBytes) {
                image = candidate;
            }
        }

        if (text.isEmpty() && image.isNull() && !formats.isEmpty()) {
            qCDebug(KRDP) << "Ignoring unsupported clipboard update with formats" << formats;
            return;
        }

        // KSystemClipboard keeps ownership of what it returns, copy into a new QMimeData
        auto newData = new QMimeData();
        if (!text.isEmpty()) {
            newData->setText(text);
        }
        if (!image.isNull()) {
            newData->setImageData(image);
            if (!pngBytes.isEmpty()) {
                newData->setData(u"image/png"_s, pngBytes);
            }
        }

        Q_EMIT clipboardDataChanged(newData);
    });
}

AbstractSession::~AbstractSession()
{
    if (d->pipeWireFd >= 0) {
        close(d->pipeWireFd);
    }
    for (auto &stream : d->streams) {
        if (stream.fd >= 0) {
            close(stream.fd);
            stream.fd = -1;
        }
    }
}

void AbstractSession::setClipboardData(std::unique_ptr<QMimeData> data)
{
    if (data) {
        KSystemClipboard::instance()->setMimeData(data.release(), QClipboard::Clipboard);
    } else {
        KSystemClipboard::instance()->clear(QClipboard::Clipboard);
    }
}

QSize AbstractSession::logicalSize() const
{
    return d->logicalSize;
}

std::optional<int> AbstractSession::activeStream() const
{
    return d->activeStream;
}

std::optional<VirtualMonitor> AbstractSession::virtualMonitor() const
{
    return d->virtualMonitor;
}

void AbstractSession::setActiveStream(int stream)
{
    Q_ASSERT(!d->virtualMonitor);
    d->activeStream = stream;
}

void AbstractSession::setVirtualMonitor(const VirtualMonitor &virtualMonitor)
{
    Q_ASSERT(!d->activeStream.has_value());
    d->virtualMonitor = virtualMonitor;
}

void AbstractSession::setRequestedMonitors(const QList<RdpMonitor> &monitors)
{
    const QList<RdpMonitor> normalized = VideoStream::normalizeMonitorLayout(monitors);
    if (d->requestedMonitors == normalized) {
        return;
    }
    d->requestedMonitors = normalized;
    onRequestedMonitorsChanged();
}

QList<RdpMonitor> AbstractSession::requestedMonitors() const
{
    return d->requestedMonitors;
}

void AbstractSession::onRequestedMonitorsChanged()
{
}

std::shared_ptr<QEvent> AbstractSession::mapPointerEventToStream(const std::shared_ptr<QEvent> &event, QSize &outStreamSize, QString &outMappingId) const
{
    outStreamSize = size();
    outMappingId.clear();
    if (!event || d->streams.isEmpty()) {
        return event;
    }

    if (event->type() != QEvent::MouseMove) {
        if (d->streams.size() == 1) {
            outMappingId = d->streams[0].mappingId;
            if (!d->streams[0].geometry.size().isEmpty()) {
                outStreamSize = d->streams[0].geometry.size();
            }
        }
        return event;
    }

    const auto *me = static_cast<const QMouseEvent *>(event.get());
    const QPoint pt = me->position().toPoint();

    qsizetype chosenIdx = 0;
    bool foundContaining = false;
    qint64 bestDistSq = std::numeric_limits<qint64>::max();
    for (qsizetype i = 0; i < d->streams.size(); ++i) {
        const QRect &g = d->streams[i].geometry;
        if (g.isEmpty()) {
            continue;
        }
        if (g.contains(pt)) {
            chosenIdx = i;
            foundContaining = true;
            break;
        }
        const qint64 dx = pt.x() < g.left() ? (g.left() - pt.x()) : (pt.x() > g.right() ? (pt.x() - g.right()) : 0);
        const qint64 dy = pt.y() < g.top() ? (g.top() - pt.y()) : (pt.y() > g.bottom() ? (pt.y() - g.bottom()) : 0);
        const qint64 distSq = dx * dx + dy * dy;
        if (distSq < bestDistSq) {
            bestDistSq = distSq;
            chosenIdx = i;
        }
    }
    Q_UNUSED(foundContaining);

    const auto &target = d->streams[chosenIdx];
    const QRect &tg = target.geometry;
    if (tg.isEmpty()) {
        outMappingId = target.mappingId;
        return event;
    }

    const qreal localX = std::clamp<qreal>(me->position().x() - tg.x(), 0.0, std::max(1, tg.width() - 1));
    const qreal localY = std::clamp<qreal>(me->position().y() - tg.y(), 0.0, std::max(1, tg.height() - 1));

    if (!target.mappingId.isEmpty()) {
        outStreamSize = tg.size();
        outMappingId = target.mappingId;
        return std::make_shared<QMouseEvent>(me->type(), QPointF(localX, localY), me->globalPosition(), me->button(), me->buttons(), me->modifiers());
    }

    // Native KWin virtual output (no portal mapping_id): translate onto matching QScreen logical rect.
    const auto screens = qGuiApp ? qGuiApp->screens() : QList<QScreen *>{};
    QScreen *matchedScreen = nullptr;
    const QString expectedTag = u"KRDP-Monitor-%1"_s.arg(chosenIdx + 1);
    for (QScreen *scr : screens) {
        if (scr && scr->name().contains(expectedTag, Qt::CaseInsensitive)) {
            matchedScreen = scr;
            break;
        }
    }
    if (!matchedScreen && chosenIdx < screens.size()) {
        matchedScreen = screens.at(chosenIdx);
    }
    if (!matchedScreen && !screens.isEmpty()) {
        matchedScreen = screens.constLast();
    }

    if (matchedScreen) {
        const QRect sg = matchedScreen->geometry();
        const qreal u = tg.width() > 0 ? (localX / tg.width()) : 0.0;
        const qreal v = tg.height() > 0 ? (localY / tg.height()) : 0.0;
        const QPointF globalPos(sg.x() + u * sg.width(), sg.y() + v * sg.height());
        outStreamSize = sg.size();
        outMappingId.clear();
        return std::make_shared<QMouseEvent>(me->type(), globalPos, me->globalPosition(), me->button(), me->buttons(), me->modifiers());
    }

    return event;
}

bool AbstractSession::isStarted() const
{
    return d->started;
}

void AbstractSession::setSize(QSize size)
{
    d->size = size;
}

void AbstractSession::setLogicalSize(QSize size)
{
    d->logicalSize = size;
}

QSize AbstractSession::size() const
{
    return d->size;
}

quint32 AbstractSession::nodeId() const
{
    return d->nodeId;
}

int AbstractSession::takePipeWireFd()
{
    return std::exchange(d->pipeWireFd, -1);
}

QList<PipeWireStreamTarget> AbstractSession::takePipeWireStreams()
{
    QList<PipeWireStreamTarget> out = d->streams;
    for (auto &s : d->streams) {
        s.fd = -1;
    }
    return out;
}

QList<PipeWireStreamTarget> AbstractSession::pipeWireStreams() const
{
    return d->streams;
}

void AbstractSession::setPipeWireStreams(const QList<PipeWireStreamTarget> &streams)
{
    for (auto &old : d->streams) {
        if (old.fd >= 0) {
            close(old.fd);
            old.fd = -1;
        }
    }
    d->streams = streams;
    if (!d->streams.isEmpty()) {
        d->nodeId = d->streams[0].nodeId;
        d->objectSerial = d->streams[0].objectSerial;
    }
    if (d->started) {
        Q_EMIT streamsChanged();
    }
}

quint64 AbstractSession::objectSerial() const
{
    return d->objectSerial;
}

void AbstractSession::setNodeId(quint32 nodeId)
{
    d->nodeId = nodeId;
}

void AbstractSession::setPipeWireFd(int fd)
{
    if (d->pipeWireFd >= 0) {
        close(d->pipeWireFd);
    }
    d->pipeWireFd = fd;
}

void AbstractSession::setStarted(bool s)
{
    d->started = s;
    if (s) {
        Q_EMIT started();
    }
}

void AbstractSession::setObjectSerial(quint64 objectSerial)
{
    d->objectSerial = objectSerial;
}
}

#include "AbstractSession.moc"
