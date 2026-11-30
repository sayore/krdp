// SPDX-FileCopyrightText: 2023 Arjen Hiemstra <ahiemstra@heimr.nl>
//
// This file is roughly based on grd-rdp-graphics-pipeline.c from Gnome Remote
// Desktop which is:
//
// SPDX-FileCopyrightText: 2021 Pascal Nowack
//
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoStream.h"
#include "VideoStreamSurface.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>
#include <unistd.h>
#include <vector>

#include <QDateTime>
#include <QQueue>
#include <QSet>

#include <freerdp/codec/progressive.h>
#include <freerdp/freerdp.h>
#include <freerdp/peer.h>
#include <freerdp/update.h>
#include <qassert.h>

#include "NetworkDetection.h"
#include "PeerContext_p.h"
#include "RdpConnection.h"

#include "krdp_logging.h"

namespace KRdp
{

namespace clk = std::chrono;

constexpr qsizetype MaximumInFlightFrames = 2; // in-flight window floor
constexpr double InFlightGain = 1.0; // window spans this many round trips of frames
constexpr double LatencyBudgetSec = 1.0; // never buffer more than this many seconds of video
constexpr double MinimumWindowFrameRate = 5.0; // floor for producer-rate window sizing (avoids stop-and-wait)
constexpr double ProducerFpsEwmaAlpha = 0.25; // smoothing for the producer-rate estimate
constexpr double RttEwmaAlpha = 0.125; // second-stage smoothing of the (already windowed) averageRTT
constexpr double MinimumValidRttMs = 5.0; // ignore implausibly-low RTT samples
constexpr double MaximumValidRttMs = 60000.0; // ignore garbage RTT samples

constexpr qsizetype HighQueueCount = 3; // Level of frames in the pending-send queue that pauses frames pre-encoder
constexpr qsizetype LowQueueCount = 1; // Level of frames in the pending-send queue that resumes the encoder

constexpr uint32_t ProgressiveCodecContextId = 1;

constexpr clk::system_clock::duration QualityUpdateInterval = clk::milliseconds(1500);
constexpr int MinAdaptiveQuality = 10;
constexpr int QualityStepUp = 5;
constexpr int QualityStepDown = 10;

struct BitrateAnchor {
    double pixels;
    double kbit;
};

// "Quality 100" targets by resolution, no fps term - matches RustDesk's base_bitrate().
constexpr std::array<BitrateAnchor, 4> FullQualityBitrateAnchors = {{
    {921'600.0, 1500.0}, // 1280x720
    {2'073'600.0, 3110.0}, // 1920x1080
    {3'686'400.0, 4500.0}, // 2560x1440
    {8'294'400.0, 7500.0}, // 3840x2160
}};

static double fullQualityKbit(double pixels)
{
    const auto *nearest = std::min_element(FullQualityBitrateAnchors.begin(), FullQualityBitrateAnchors.end(), [pixels](const auto &a, const auto &b) {
        return std::abs(a.pixels - pixels) < std::abs(b.pixels - pixels);
    });
    return nearest->kbit * (pixels / nearest->pixels);
}

struct RdpCapsInformation {
    uint32_t version;
    RDPGFX_CAPSET capSet;
    bool avcSupported : 1 = false;
    bool yuv420Supported : 1 = false;
};

const char *capVersionToString(uint32_t version)
{
    switch (version) {
    case RDPGFX_CAPVERSION_107:
        return "RDPGFX_CAPVERSION_107";
    case RDPGFX_CAPVERSION_106:
        return "RDPGFX_CAPVERSION_106";
    case RDPGFX_CAPVERSION_105:
        return "RDPGFX_CAPVERSION_105";
    case RDPGFX_CAPVERSION_104:
        return "RDPGFX_CAPVERSION_104";
    case RDPGFX_CAPVERSION_103:
        return "RDPGFX_CAPVERSION_103";
    case RDPGFX_CAPVERSION_102:
        return "RDPGFX_CAPVERSION_102";
    case RDPGFX_CAPVERSION_101:
        return "RDPGFX_CAPVERSION_101";
    case RDPGFX_CAPVERSION_10:
        return "RDPGFX_CAPVERSION_10";
    case RDPGFX_CAPVERSION_81:
        return "RDPGFX_CAPVERSION_81";
    case RDPGFX_CAPVERSION_8:
        return "RDPGFX_CAPVERSION_8";
    default:
        return "UNKNOWN_VERSION";
    }
}

BOOL gfxChannelIdAssigned(RdpgfxServerContext *context, uint32_t channelId)
{
    auto stream = reinterpret_cast<VideoStream *>(context->custom);
    if (stream->onChannelIdAssigned(channelId)) {
        return TRUE;
    }
    return FALSE;
}

uint32_t gfxCapsAdvertise(RdpgfxServerContext *context, const RDPGFX_CAPS_ADVERTISE_PDU *capsAdvertise)
{
    auto stream = reinterpret_cast<VideoStream *>(context->custom);
    return stream->onCapsAdvertise(capsAdvertise);
}

uint32_t gfxFrameAcknowledge(RdpgfxServerContext *context, const RDPGFX_FRAME_ACKNOWLEDGE_PDU *frameAcknowledge)
{
    auto stream = reinterpret_cast<VideoStream *>(context->custom);
    return stream->onFrameAcknowledge(frameAcknowledge);
}

uint32_t gfxQoEFrameAcknowledge(RdpgfxServerContext *, const RDPGFX_QOE_FRAME_ACKNOWLEDGE_PDU *)
{
    return CHANNEL_RC_OK;
}

class KRDP_NO_EXPORT VideoStream::Private
{
public:
    using RdpGfxContextPtr = std::unique_ptr<RdpgfxServerContext, decltype(&rdpgfx_server_context_free)>;
    using ProgressiveContextPtr = std::unique_ptr<PROGRESSIVE_CONTEXT, decltype(&progressive_context_free)>;

    RdpConnection *session;
    std::atomic<int> activeEncodingMode{-1};
    EncodingMode negotiatedDesktopMode = EncodingMode::Progressive;
    std::vector<std::unique_ptr<VideoStreamSurface>> surfaces;
    std::vector<uint16_t> extraGreeterSurfaceIds;

    mutable std::mutex monitorLayoutMutex;
    QList<RdpMonitor> requestedMonitors;
    QSize compositeSize;

    RdpGfxContextPtr gfxContext = RdpGfxContextPtr(nullptr, rdpgfx_server_context_free);
    ProgressiveContextPtr progressive = ProgressiveContextPtr(nullptr, progressive_context_free);
    std::mutex gfxMutex;

    uint32_t frameId = 1;
    uint32_t channelId = 0;
    uint16_t nextSurfaceId = 1;
    std::atomic<bool> enabled{false};
    bool streamingEnabled = false;
    std::atomic<bool> capsConfirmed{false};
    std::atomic<bool> closing{false};
    bool channelOpen = false;

    std::jthread frameSubmissionThread;
    std::mutex frameQueueMutex;
    std::condition_variable frameQueueCv;
    QQueue<VideoFrame> frameQueue;
    QSet<uint32_t> pendingFrames;
    bool frameAcknowledgementSuspended = false;
    std::mutex pendingFramesMutex;

    uint64_t framesSent = 0;
    uint64_t acksReceived = 0;
    clk::steady_clock::time_point inFlightBlockedSince{};
    bool stallWarningLogged = false;

    std::atomic_int requestedFrameRate = 60;
    std::atomic<qsizetype> maxInFlight{MaximumInFlightFrames}; // recomputed from RTT on rttChanged
    // Producer-rate estimate for window sizing (see VideoStream::effectiveProducerFps()).
    std::atomic<uint64_t> producedFrames = 0; // frames entering krdp; written from frame callbacks
    uint64_t lastProducedFrames = 0; // touched only by updateInFlightWindow()
    clk::steady_clock::time_point lastProducerRateUpdate{}; // touched only by updateInFlightWindow()
    double smoothedProducerFps = MinimumWindowFrameRate; // touched only by updateInFlightWindow()
    // RTT smoothing for window sizing (see updateInFlightWindow()); touched only there.
    double smoothedRttMs = 0.0; // EWMA of valid averageRTT samples
    bool hasSmoothedRtt = false;
    double baseRttMs = 0.0; // session-minimum valid RTT (path BDP floor)
    bool hasBaseRtt = false;

    bool initialized = false;
    quint8 quality = 100;
    quint8 qualityCap = 100;
    bool adaptiveQuality = true;
    clk::system_clock::time_point lastQualityUpdate;
};

QList<RdpMonitor> VideoStream::normalizeMonitorLayout(const QList<RdpMonitor> &monitors)
{
    if (monitors.isEmpty()) {
        return {};
    }

    constexpr qsizetype MaxRdpMonitors = 16;
    constexpr int MaxRdpDesktopDimension = 32766;

    QList<RdpMonitor> out;
    out.reserve(std::min<qsizetype>(monitors.size(), MaxRdpMonitors));

    int minLeft = std::numeric_limits<int>::max();
    int minTop = std::numeric_limits<int>::max();
    for (qsizetype i = 0; i < std::min<qsizetype>(monitors.size(), MaxRdpMonitors); ++i) {
        RdpMonitor mon = monitors[i];
        const int w = std::clamp(mon.geometry.width(), 200, 8192) & ~1;
        const int h = std::clamp(mon.geometry.height(), 200, 8192) & ~1;
        mon.geometry = QRect(mon.geometry.x(), mon.geometry.y(), w, h);
        mon.scale = std::clamp(mon.scale, 0.5, 4.0);
        minLeft = std::min(minLeft, mon.geometry.x());
        minTop = std::min(minTop, mon.geometry.y());
        out.push_back(mon);
    }

    for (auto &mon : out) {
        mon.geometry.translate(-minLeft, -minTop);
    }

    bool needsRepack = false;
    for (qsizetype i = 0; i < out.size() && !needsRepack; ++i) {
        const QRect &ri = out[i].geometry;
        if (ri.x() < 0 || ri.y() < 0 || ri.x() + ri.width() > MaxRdpDesktopDimension || ri.y() + ri.height() > MaxRdpDesktopDimension) {
            needsRepack = true;
            break;
        }
        for (qsizetype j = i + 1; j < out.size(); ++j) {
            if (ri.intersects(out[j].geometry)) {
                needsRepack = true;
                break;
            }
        }
    }

    if (needsRepack) {
        int curX = 0;
        int curY = 0;
        int rowHeight = 0;
        QList<RdpMonitor> packed;
        packed.reserve(out.size());
        for (auto mon : out) {
            const int w = mon.geometry.width();
            const int h = mon.geometry.height();
            if (curX > 0 && curX + w > MaxRdpDesktopDimension) {
                curX = 0;
                curY += rowHeight;
                rowHeight = 0;
            }
            if (curY + h > MaxRdpDesktopDimension) {
                break;
            }
            mon.geometry = QRect(curX, curY, w, h);
            curX += w;
            rowHeight = std::max(rowHeight, h);
            packed.push_back(mon);
        }
        out = std::move(packed);
    }

    bool foundPrimary = false;
    for (auto &mon : out) {
        if (mon.isPrimary) {
            if (!foundPrimary) {
                foundPrimary = true;
            } else {
                mon.isPrimary = false;
            }
        }
    }
    if (!foundPrimary && !out.isEmpty()) {
        out[0].isPrimary = true;
    }

    return out;
}

QRect VideoStream::monitorLayoutBoundingRect(const QList<RdpMonitor> &monitors)
{
    QRect bounds;
    for (const auto &mon : monitors) {
        bounds |= mon.geometry;
    }
    return bounds;
}

static QString encodingModeName(VideoStream::EncodingMode mode)
{
    switch (mode) {
    case VideoStream::EncodingMode::H264:
        return QStringLiteral("h264");
    case VideoStream::EncodingMode::Progressive:
        return QStringLiteral("progressive");
    }
    Q_UNREACHABLE();
}

bool VideoStream::h264Disabled()
{
    static const bool h264Disabled = qEnvironmentVariableIntValue("KRDP_DISABLE_H264") != 0;
    return h264Disabled;
}

static RECTANGLE_16 toRectangle16(const QRect &rect)
{
    RECTANGLE_16 result = {};
    result.left = rect.left();
    result.top = rect.top();
    result.right = rect.right() + 1;
    result.bottom = rect.bottom() + 1;
    return result;
}

static std::optional<REGION16> toRegion16(const QRegion &region, const QRect &frameRect)
{
    REGION16 invalidRegion = {};
    region16_init(&invalidRegion);

    const QRegion clipped = region.isEmpty() ? QRegion(frameRect) : region.intersected(frameRect);
    for (const QRect &rect : clipped) {
        if (!rect.isValid()) {
            continue;
        }

        const RECTANGLE_16 rectangle = toRectangle16(rect);
        if (!region16_union_rect(&invalidRegion, &invalidRegion, &rectangle)) {
            region16_uninit(&invalidRegion);
            return std::nullopt;
        }
    }

    if (region16_is_empty(&invalidRegion)) {
        const RECTANGLE_16 fullFrame = toRectangle16(frameRect);
        if (!region16_union_rect(&invalidRegion, &invalidRegion, &fullFrame)) {
            region16_uninit(&invalidRegion);
            return std::nullopt;
        }
    }

    return invalidRegion;
}

VideoStream::VideoStream(RdpConnection *session)
    : QObject(nullptr)
    , d(std::make_unique<Private>())
{
    d->session = session;
    d->surfaces.push_back(std::make_unique<VideoStreamSurface>(this, 0));
}

std::optional<VideoStream::EncodingMode> VideoStream::activeEncodingMode() const
{
    const int raw = d->activeEncodingMode.load(std::memory_order_acquire);
    if (raw < 0) {
        return std::nullopt;
    }
    return static_cast<EncodingMode>(raw);
}

void VideoStream::setActiveEncodingMode(EncodingMode mode, bool forceSurfaceInit)
{
    const auto current = activeEncodingMode();
    if (!forceSurfaceInit && current == mode) {
        return;
    }

    {
        std::lock_guard lock(d->frameQueueMutex);
        d->frameQueue.clear();
    }
    d->frameQueueCv.notify_all();
    if (d->session->isAuthenticated()) {
        for (auto &surf : d->surfaces) {
            surf->setActiveEncodingMode(mode, d->quality, d->requestedFrameRate.load());
        }
    }
    d->activeEncodingMode.store(static_cast<int>(mode), std::memory_order_release);
}

void VideoStream::onSurfaceSizeChanged(int monitorIndex, const QSize &newSize)
{
    if (monitorIndex >= 0 && static_cast<size_t>(monitorIndex) < d->surfaces.size()) {
        d->surfaces[monitorIndex]->size = newSize;
    }
    if (d->surfaces.size() <= 1) {
        setSize(newSize);
        return;
    }
    QRect total;
    for (const auto &surf : d->surfaces) {
        const QSize sz = !surf->size.isEmpty() ? surf->size : surf->requestedSize;
        if (!sz.isEmpty()) {
            total |= QRect(surf->outputOrigin, sz);
        }
    }
    if (!total.isEmpty()) {
        setSize(total.size());
    }
}

void VideoStream::setSize(const QSize &newSize)
{
    if (d->compositeSize == newSize) {
        return;
    }

    d->compositeSize = newSize;
    if (!d->surfaces.empty() && d->surfaces.size() == 1) {
        d->surfaces[0]->size = newSize;
    }
    Q_EMIT sizeChanged(newSize);
}

bool VideoStream::streamingEnabled() const
{
    return d->streamingEnabled;
}

void VideoStream::failVideoInitialization()
{
    d->session->close(RdpConnection::CloseReason::VideoInitFailed);
}

VideoStream::~VideoStream()
{
    close();
}

bool VideoStream::initialize()
{
    if (d->initialized) {
        return true;
    }

    d->gfxContext.reset(rdpgfx_server_context_new(contextForPeer(d->session->rdpPeer())->virtualChannelManager));
    if (!d->gfxContext) {
        qCWarning(KRDP) << "Failed to create graphics pipeline context";
        return false;
    }

    d->gfxContext->custom = this;
    d->gfxContext->ChannelIdAssigned = gfxChannelIdAssigned;
    d->gfxContext->CapsAdvertise = gfxCapsAdvertise;
    d->gfxContext->FrameAcknowledge = gfxFrameAcknowledge;
    d->gfxContext->QoeFrameAcknowledge = gfxQoEFrameAcknowledge;
    d->gfxContext->rdpcontext = d->session->rdpPeerContext();

    if (!d->gfxContext->Initialize(d->gfxContext.get(), FALSE)) {
        qCWarning(KRDP) << "Failed to initialize graphics pipeline context";
        d->gfxContext.reset();
        return false;
    }

    d->progressive.reset(progressive_context_new(TRUE));
    if (!d->progressive) {
        qCWarning(KRDP) << "Failed to create progressive codec context";
        d->gfxContext.reset();
        return false;
    }

    // Clients like mstsc only send a monitor layout when their window changes, so start
    // from the desktop size the client asked for when connecting.
    if (!d->surfaces[0]->requestedSize.isValid()) {
        auto settings = d->session->rdpPeerContext()->settings;
        const QSize clientSize(freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth), freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight));
        if (!clientSize.isEmpty()) {
            setRequestedSize(clientSize);
        }
    }

    d->closing.store(false, std::memory_order_release);
    d->initialized = true;

    connect(d->session->networkDetection(), &NetworkDetection::rttChanged, this, &VideoStream::updateInFlightWindow);
    connect(d->session->networkDetection(), &NetworkDetection::bandwidthChanged, this, &VideoStream::updateAdaptiveQuality);

    d->frameSubmissionThread = std::jthread([this](std::stop_token token) {
        while (!token.stop_requested() && !d->closing.load(std::memory_order_acquire)) {
            const bool capsReady = d->capsConfirmed.load(std::memory_order_acquire);
            if (!d->gfxContext || !capsReady) {
                d->inFlightBlockedSince = {};
                d->stallWarningLogged = false;
                std::unique_lock lock(d->frameQueueMutex);
                d->frameQueueCv.wait_for(lock, std::chrono::milliseconds(10), [&]() {
                    return token.stop_requested() || d->closing.load(std::memory_order_acquire) || d->capsConfirmed.load(std::memory_order_acquire);
                });
                continue;
            }

            if (!hasInFlightCapacity()) {
                bool hasQueued = false;
                {
                    std::lock_guard lock(d->frameQueueMutex);
                    hasQueued = !d->frameQueue.isEmpty();
                }
                if (hasQueued) {
                    const auto now = clk::steady_clock::now();
                    if (d->inFlightBlockedSince == clk::steady_clock::time_point{}) {
                        d->inFlightBlockedSince = now;
                    } else if (!d->stallWarningLogged && (now - d->inFlightBlockedSince) >= clk::milliseconds(2000)) {
                        d->stallWarningLogged = true;
                        QList<uint32_t> pendingList;
                        bool ackSuspended = false;
                        {
                            std::lock_guard lock(d->pendingFramesMutex);
                            pendingList = d->pendingFrames.values();
                            ackSuspended = d->frameAcknowledgementSuspended;
                        }
                        std::sort(pendingList.begin(), pendingList.end());
                        qCWarning(KRDP) << "RDPGFX frame submission stalled for >2s waiting for FrameAcknowledge:"
                                        << "pendingCount=" << pendingList.size() << "pendingIds=" << pendingList << "maxInFlight=" << d->maxInFlight.load()
                                        << "ackSuspended=" << ackSuspended << "framesSent=" << d->framesSent << "acksReceived=" << d->acksReceived;
                    }
                }
                std::unique_lock lock(d->frameQueueMutex);
                d->frameQueueCv.wait_for(lock, std::chrono::milliseconds(5), [&]() {
                    return token.stop_requested() || d->closing.load(std::memory_order_acquire) || hasInFlightCapacity();
                });
                continue;
            }
            d->inFlightBlockedSince = {};
            d->stallWarningLogged = false;

            VideoFrame nextFrame;
            {
                std::unique_lock lock(d->frameQueueMutex);
                if (d->frameQueue.isEmpty()) {
                    const int fps = std::clamp(d->requestedFrameRate.load(), 1, 240);
                    d->frameQueueCv.wait_for(lock, std::chrono::milliseconds(std::max(1, 1000 / fps)), [&]() {
                        return token.stop_requested() || d->closing.load(std::memory_order_acquire) || !d->frameQueue.isEmpty();
                    });
                }
                if (!d->frameQueue.isEmpty()) {
                    nextFrame = d->frameQueue.takeFirst();
                }
            }
            if (nextFrame.size.isEmpty()) {
                continue;
            }
            sendFrame(nextFrame);
        }
    });

    qCInfo(KRDP) << "Video stream initialized with H.264" << (h264Disabled() ? "disabled" : "enabled");

    return true;
}

void VideoStream::close()
{
    d->closing.store(true, std::memory_order_release);
    d->capsConfirmed.store(false, std::memory_order_release);

    if (d->frameSubmissionThread.joinable()) {
        d->frameSubmissionThread.request_stop();
        d->frameQueueCv.notify_all();
        d->frameSubmissionThread.join();
    }

    if (d->gfxContext && d->channelOpen) {
        d->gfxContext->Close(d->gfxContext.get());
        d->channelOpen = false;
    }

    {
        std::lock_guard gfxLock(d->gfxMutex);
        {
            std::lock_guard lock(d->pendingFramesMutex);
            d->pendingFrames.clear();
            d->frameAcknowledgementSuspended = false;
        }
        {
            std::lock_guard lock(d->frameQueueMutex);
            d->frameQueue.clear();
        }

        resetLocalSurfaceState();
        d->gfxContext.reset();
    }
    d->activeEncodingMode.store(-1, std::memory_order_release);
    d->initialized = false;

    // The session thread closes the graphics channel. PipeWire QObjects must be
    // stopped and destroyed on the capture thread, alongside their queued events.
    QMetaObject::invokeMethod(this, [this]() {
        if (d->closing.load(std::memory_order_acquire)) {
            d->surfaces.resize(1);
            d->surfaces.front()->stopCapture();
        }
    });
    Q_EMIT closed();
}

void VideoStream::queueFrame(const KRdp::VideoFrame &frame)
{
    if (d->closing.load(std::memory_order_acquire) || d->session->state() != RdpConnection::State::Streaming || !d->enabled.load(std::memory_order_acquire)) {
        return;
    }
    d->producedFrames.fetch_add(1, std::memory_order_relaxed);

    const auto mode = activeEncodingMode();
    if (mode == EncodingMode::H264) {
        std::lock_guard lock(d->frameQueueMutex);
        if (frame.isKeyFrame) {
            // Only drop stale frames belonging to the SAME monitor so sibling monitors keep their keyframes.
            d->frameQueue.removeIf([idx = frame.monitorIndex](const VideoFrame &queued) {
                return queued.monitorIndex == idx;
            });
        }
        d->frameQueue.append(frame);
    } else if (mode == EncodingMode::Progressive) {
        std::lock_guard lock(d->frameQueueMutex);
        // Coalesce raster updates per monitor, accumulating damage for that monitor only.
        QRegion lastDamage;
        for (const auto &queued : std::as_const(d->frameQueue)) {
            if (queued.monitorIndex == frame.monitorIndex) {
                lastDamage += queued.damage;
            }
        }
        d->frameQueue.removeIf([idx = frame.monitorIndex](const VideoFrame &queued) {
            return queued.monitorIndex == idx;
        });
        VideoFrame nextFrame = frame;
        nextFrame.damage += lastDamage;
        d->frameQueue.append(std::move(nextFrame));
    }
    d->frameQueueCv.notify_one();
    updateBackpressure();
}

void VideoStream::reset()
{
    for (auto &surf : d->surfaces) {
        surf->pendingReset.store(true, std::memory_order_release);
    }
}

bool VideoStream::enabled() const
{
    return d->enabled.load(std::memory_order_acquire);
}

void VideoStream::setEnabled(bool enabled)
{
    if (d->enabled.exchange(enabled, std::memory_order_acq_rel) == enabled) {
        return;
    }

    Q_EMIT enabledChanged();
}

void VideoStream::setStreamingEnabled(bool enabled)
{
    if (d->streamingEnabled == enabled) {
        return;
    }

    d->streamingEnabled = enabled;
    for (auto &surf : d->surfaces) {
        surf->setStreamingEnabled(enabled);
    }
}

void VideoStream::applyQuality()
{
    for (auto &surf : d->surfaces) {
        surf->setVideoQuality(d->quality);
    }
}

void VideoStream::setVideoQuality(quint8 quality)
{
    d->qualityCap = quality;
    d->quality = d->adaptiveQuality ? std::min(d->quality, d->qualityCap) : d->qualityCap;
    applyQuality();
}

void VideoStream::setAdaptiveQuality(bool enabled)
{
    if (d->adaptiveQuality == enabled) {
        return;
    }
    d->adaptiveQuality = enabled;
    if (!enabled) {
        d->quality = d->qualityCap;
        applyQuality();
    }
}

void VideoStream::seedQuality(quint8 quality)
{
    if (!d->adaptiveQuality || activeEncodingMode() != EncodingMode::H264) {
        return;
    }
    const quint8 hi = std::max<quint8>(d->qualityCap, quint8(MinAdaptiveQuality));
    d->quality = std::clamp<quint8>(quality, quint8(MinAdaptiveQuality), hi);
    applyQuality();
}

void VideoStream::setRequestedSize(const QSize &rawSize)
{
    if (rawSize.isEmpty()) {
        return;
    }
    // Enforce even pixel dimensions (>= 200x200) so YUV420 H.264 encoders (libx264 / VAAPI)
    // and RDPGFX AVC420 surfaces never fail on odd window drag sizes.
    const QSize size(std::clamp(rawSize.width(), 200, 8192) & ~1, std::clamp(rawSize.height(), 200, 8192) & ~1);
    const bool sizeChanged = (d->surfaces[0]->requestedSize != size);
    if (sizeChanged) {
        // Restore target quality and pause adaptive down-scaling across encoder
        // restarts so dynamic window resizes do not degrade stream sharpness.
        d->lastQualityUpdate = clk::system_clock::now();
        d->quality = d->qualityCap;
    }
    d->surfaces[0]->setRequestedSize(size);
    if (sizeChanged) {
        applyQuality();
    }
}

void VideoStream::setRequestedMonitorLayout(const QList<RdpMonitor> &monitors)
{
    const QList<RdpMonitor> normalized = normalizeMonitorLayout(monitors);
    if (normalized.isEmpty()) {
        return;
    }

    bool changed = false;
    {
        std::lock_guard lock(d->monitorLayoutMutex);
        if (d->requestedMonitors != normalized) {
            d->requestedMonitors = normalized;
            changed = true;
        }
    }

    if (!changed) {
        return;
    }

    d->lastQualityUpdate = clk::system_clock::now();
    d->quality = d->qualityCap;

    if (d->surfaces.size() == 1) {
        if (normalized.size() == 1) {
            d->surfaces[0]->outputOrigin = QPoint(0, 0);
            d->surfaces[0]->setRequestedSize(normalized[0].geometry.size());
        } else {
            // Until per-monitor PipeWire streams are bound, update primary/composite request
            for (const auto &m : normalized) {
                if (m.isPrimary) {
                    d->surfaces[0]->setRequestedSize(m.geometry.size());
                    break;
                }
            }
        }
    } else if (d->surfaces.size() == static_cast<size_t>(normalized.size())) {
        for (qsizetype i = 0; i < normalized.size(); ++i) {
            d->surfaces[i]->outputOrigin = normalized[i].geometry.topLeft();
            d->surfaces[i]->setRequestedSize(normalized[i].geometry.size());
            d->surfaces[i]->pendingReset.store(true, std::memory_order_release);
        }
    } else {
        reset();
    }

    applyQuality();
    Q_EMIT requestedMonitorLayoutChanged(normalized);
}

QList<RdpMonitor> VideoStream::requestedMonitorLayout() const
{
    std::lock_guard lock(d->monitorLayoutMutex);
    return d->requestedMonitors;
}

void VideoStream::setPipeWireSource(quint32 nodeId, quint64 objectSerial, int fd)
{
    if (d->surfaces.size() > 1) {
        std::lock_guard gfxLock(d->gfxMutex);
        for (size_t i = 1; i < d->surfaces.size(); ++i) {
            if (d->surfaces[i]->encodedStream) {
                d->surfaces[i]->encodedStream->stop();
            }
            if (d->surfaces[i]->sourceStream) {
                d->surfaces[i]->sourceStream->stopStreaming();
            }
        }
        d->surfaces.resize(1);
    }
    d->surfaces[0]->outputOrigin = QPoint(0, 0);
    d->surfaces[0]->pendingReset.store(true, std::memory_order_release);
    d->surfaces[0]->setPipeWireSource(nodeId, objectSerial, fd);
}

void VideoStream::setPipeWireSources(const QList<PipeWireStreamTarget> &sources)
{
    if (sources.isEmpty()) {
        return;
    }
    if (sources.size() == 1 && sources[0].geometry.topLeft().isNull()) {
        if (!sources[0].geometry.size().isEmpty()) {
            d->surfaces[0]->setRequestedSize(sources[0].geometry.size());
        }
        setPipeWireSource(sources[0].nodeId, sources[0].objectSerial, sources[0].fd);
        return;
    }

    const auto mode = activeEncodingMode();
    {
        std::lock_guard gfxLock(d->gfxMutex);
        destroySurface();
        {
            std::lock_guard qLock(d->frameQueueMutex);
            d->frameQueue.clear();
        }

        if (d->surfaces.size() > static_cast<size_t>(sources.size())) {
            for (size_t i = static_cast<size_t>(sources.size()); i < d->surfaces.size(); ++i) {
                if (d->surfaces[i]->encodedStream) {
                    d->surfaces[i]->encodedStream->stop();
                }
                if (d->surfaces[i]->sourceStream) {
                    d->surfaces[i]->sourceStream->stopStreaming();
                }
            }
            d->surfaces.resize(static_cast<size_t>(sources.size()));
        }
        while (d->surfaces.size() < static_cast<size_t>(sources.size())) {
            const int idx = static_cast<int>(d->surfaces.size());
            d->surfaces.push_back(std::make_unique<VideoStreamSurface>(this, idx));
        }
    }

    for (qsizetype i = 0; i < sources.size(); ++i) {
        auto &surf = *d->surfaces[static_cast<size_t>(i)];
        surf.monitorIndex = static_cast<int>(i);
        surf.outputOrigin = sources[i].geometry.topLeft();
        if (!sources[i].geometry.size().isEmpty()) {
            surf.requestedSize = sources[i].geometry.size();
            if (surf.size.isEmpty()) {
                surf.size = sources[i].geometry.size();
            }
        }
        surf.pendingReset.store(true, std::memory_order_release);

        // If this surface is already actively streaming the exact same PipeWire node, keep its
        // live encoder running seamlessly rather than tearing down or double-starting it!
        const bool sameActiveNode = (sources[i].nodeId != 0 && surf.nodeId == sources[i].nodeId && (surf.encodedStream || surf.sourceStream));
        if (sameActiveNode) {
            if (sources[i].fd >= 0 && sources[i].fd != surf.pipeWireFd) {
                ::close(sources[i].fd);
            }
            if (!sources[i].geometry.size().isEmpty()) {
                surf.setRequestedSize(sources[i].geometry.size());
            }
            surf.setStreamingEnabled(d->streamingEnabled);
            continue;
        }

        if (surf.pipeWireFd >= 0 && surf.pipeWireFd != sources[i].fd) {
            ::close(surf.pipeWireFd);
        }
        surf.nodeId = sources[i].nodeId;
        surf.objectSerial = sources[i].objectSerial;
        surf.pipeWireFd = sources[i].fd;
        surf.lastKeyFrameData.clear();
        surf.lastKeyFrameSize = {};

        if (d->session->isAuthenticated() && mode.has_value()) {
            // setActiveEncodingMode configures objectSerial/nodeId/dup(pipeWireFd) and starts once if streamingEnabled.
            surf.setActiveEncodingMode(*mode, d->quality, d->requestedFrameRate.load());
        } else {
            surf.setPipeWireSource(sources[i].nodeId, sources[i].objectSerial, sources[i].fd);
            surf.setStreamingEnabled(d->streamingEnabled);
        }
    }

    qCInfo(KRDP) << "Configured" << sources.size() << "multi-monitor PipeWire video stream(s)";
}

void VideoStream::onSessionAuthenticated()
{
    if (!d->initialized) {
        return;
    }
    qCInfo(KRDP) << "VideoStream switching to authenticated desktop mode:" << encodingModeName(d->negotiatedDesktopMode);
    reset();
    setActiveEncodingMode(d->negotiatedDesktopMode, true);
}

bool VideoStream::onChannelIdAssigned(uint32_t channelId)
{
    d->channelId = channelId;
    qCInfo(KRDP) << "RDPGFX channel id assigned:" << channelId;

    return true;
}

uint32_t VideoStream::onCapsAdvertise(const RDPGFX_CAPS_ADVERTISE_PDU *capsAdvertise)
{
    if (d->closing.load(std::memory_order_acquire)) {
        return CHANNEL_RC_OK;
    }

    // Windows clients (mstsc / vmconnect) send CapsAdvertise twice: once during
    // initial setup and again after confirming. Serialize with frameSubmissionThread
    // via gfxMutex and reset local surface tracking WITHOUT sending DeleteSurface
    // before CapsConfirm (which violates MS-RDPEGFX re-negotiation ordering).
    bool isReAdvertise = false;
    {
        std::lock_guard gfxLock(d->gfxMutex);
        if (d->capsConfirmed.exchange(false, std::memory_order_acq_rel)) {
            isReAdvertise = true;
            reset();
            resetLocalSurfaceState();
            std::lock_guard lock(d->pendingFramesMutex);
            d->pendingFrames.clear();
            d->frameAcknowledgementSuspended = false;
        }
    }

    auto capsSets = capsAdvertise->capsSets;
    auto count = capsAdvertise->capsSetCount;

    std::vector<RdpCapsInformation> capsInformation;
    capsInformation.reserve(count);

    qCInfo(KRDP) << "RDPGFX CapsAdvertise received (reAdvertise=" << isReAdvertise << ", count=" << count << "):";
    for (int i = 0; i < count; ++i) {
        auto set = capsSets[i];

        RdpCapsInformation caps;
        caps.version = set.version;
        caps.capSet = set;

        switch (caps.version) {
        case RDPGFX_CAPVERSION_107:
        case RDPGFX_CAPVERSION_106:
        case RDPGFX_CAPVERSION_105:
        case RDPGFX_CAPVERSION_104:
            caps.yuv420Supported = true;
            Q_FALLTHROUGH();
        case RDPGFX_CAPVERSION_103:
        case RDPGFX_CAPVERSION_102:
        case RDPGFX_CAPVERSION_101:
        case RDPGFX_CAPVERSION_10:
            if (!(set.flags & RDPGFX_CAPS_FLAG_AVC_DISABLED)) {
                caps.avcSupported = true;
            }
            break;
        case RDPGFX_CAPVERSION_81:
            if (set.flags & RDPGFX_CAPS_FLAG_AVC420_ENABLED) {
                caps.avcSupported = true;
                caps.yuv420Supported = true;
            }
            break;
        case RDPGFX_CAPVERSION_8:
            break;
        }

        qCInfo(KRDP) << " " << capVersionToString(caps.version) << "flags:" << Qt::hex << set.flags << Qt::dec << "AVC:" << caps.avcSupported
                     << "YUV420:" << caps.yuv420Supported;

        capsInformation.push_back(caps);
    }

    const bool supportsProgresive = !capsInformation.empty();

    const bool supportsH264 = std::any_of(capsInformation.begin(), capsInformation.end(), [](const RdpCapsInformation &caps) {
        return caps.avcSupported && caps.yuv420Supported;
    });

    EncodingMode negotiatedMode = EncodingMode::Progressive;
    if (!h264Disabled() && supportsH264) {
        negotiatedMode = EncodingMode::H264;
    } else if (!supportsProgresive) {
        qCWarning(KRDP) << "Client advertised no usable graphics capability sets";
        d->session->close(RdpConnection::CloseReason::VideoInitFailed);
        return CHANNEL_RC_INITIALIZATION_ERROR;
    }

    d->negotiatedDesktopMode = negotiatedMode;
    const bool authenticated = d->session->isAuthenticated();
    const EncodingMode initialMode = authenticated ? negotiatedMode : EncodingMode::Progressive;

    if (authenticated) {
        if (d->closing.load(std::memory_order_acquire)) {
            return CHANNEL_RC_OK;
        }
        QMetaObject::invokeMethod(
            this,
            [this, initialMode]() {
                setActiveEncodingMode(initialMode);
            },
            Qt::BlockingQueuedConnection); // RDP callbacks are on the rdpgfx thread, VideoStream PipeWire objects live on the main thread
    } else {
        // Strict pre-auth isolation: never instantiate PipeWire streams or block on
        // the Qt main thread while in PendingInBandGreeter mode.
        {
            std::lock_guard lock(d->frameQueueMutex);
            d->frameQueue.clear();
        }
        d->activeEncodingMode.store(static_cast<int>(EncodingMode::Progressive), std::memory_order_release);
    }

    auto maxVersion = std::max_element(capsInformation.begin(), capsInformation.end(), [](const auto &first, const auto &second) {
        return first.version < second.version;
    });

    qCInfo(KRDP) << "Selected encoding mode:" << encodingModeName(initialMode) << (authenticated ? "" : "(in-band greeter mode)")
                 << "caps:" << capVersionToString(maxVersion->version) << "flags:" << Qt::hex << maxVersion->capSet.flags << Qt::dec;

    UINT status = CHANNEL_RC_OK;
    {
        std::lock_guard gfxLock(d->gfxMutex);
        if (d->closing.load(std::memory_order_acquire) || !d->gfxContext) {
            return CHANNEL_RC_OK;
        }
        RDPGFX_CAPS_CONFIRM_PDU capsConfirmPdu;
        capsConfirmPdu.capsSet = &(maxVersion->capSet);
        status = d->gfxContext->CapsConfirm(d->gfxContext.get(), &capsConfirmPdu);
        if (status != CHANNEL_RC_OK) {
            qCWarning(KRDP) << "CapsConfirm failed" << status;
            return status;
        }
        d->capsConfirmed.store(true, std::memory_order_release);
    }
    d->frameQueueCv.notify_all();

    Q_EMIT capsConfirmed();
    return CHANNEL_RC_OK;
}

uint32_t VideoStream::onFrameAcknowledge(const RDPGFX_FRAME_ACKNOWLEDGE_PDU *frameAcknowledge)
{
    const uint32_t id = frameAcknowledge->frameId;

    {
        std::lock_guard lock(d->pendingFramesMutex);

        const bool wasSuspended = d->frameAcknowledgementSuspended;
        d->frameAcknowledgementSuspended = frameAcknowledge->queueDepth == SUSPEND_FRAME_ACKNOWLEDGEMENT;
        if (d->frameAcknowledgementSuspended) {
            if (!wasSuspended) {
                qCInfo(KRDP) << "Client suspended RDPGFX frame acknowledgements (frameId=" << id << ", totalDecoded=" << frameAcknowledge->totalFramesDecoded
                             << ")";
            }
            d->pendingFrames.clear();
            d->frameQueueCv.notify_one();
            return CHANNEL_RC_OK;
        }
        if (wasSuspended) {
            qCInfo(KRDP) << "Client resumed RDPGFX frame acknowledgements (frameId=" << id << ", queueDepth=" << frameAcknowledge->queueDepth << ")";
        }

        // Frames on the single ordered RDPGFX DVC are decoded in FIFO order. Removing
        // both the exact frameId and any older pending frameIds (wraparound-safe)
        // prevents coalesced or skipped ACKs from permanently saturating the window.
        int erasedCount = 0;
        for (auto itr = d->pendingFrames.begin(); itr != d->pendingFrames.end();) {
            if (static_cast<int32_t>(id - *itr) >= 0) {
                itr = d->pendingFrames.erase(itr);
                erasedCount++;
            } else {
                ++itr;
            }
        }

        if (erasedCount == 0) {
            qCWarning(KRDP) << "Got frame acknowledge for an unknown frame:" << id << "(queueDepth=" << frameAcknowledge->queueDepth
                            << ", totalDecoded=" << frameAcknowledge->totalFramesDecoded << ")";
            return CHANNEL_RC_OK;
        }

        d->acksReceived++;
        if (d->acksReceived <= 10) {
            qCInfo(KRDP) << "RDPGFX FrameAcknowledge #" << d->acksReceived << "frameId=" << id << "queueDepth=" << frameAcknowledge->queueDepth
                         << "totalDecoded=" << frameAcknowledge->totalFramesDecoded << "erased=" << erasedCount
                         << "pendingRemaining=" << d->pendingFrames.size();
        } else {
            qCDebug(KRDP) << "RDPGFX FrameAcknowledge #" << d->acksReceived << "frameId=" << id << "queueDepth=" << frameAcknowledge->queueDepth
                          << "totalDecoded=" << frameAcknowledge->totalFramesDecoded << "erased=" << erasedCount
                          << "pendingRemaining=" << d->pendingFrames.size();
        }
    }

    d->frameQueueCv.notify_one();
    return CHANNEL_RC_OK;
}

void VideoStream::onPacketReceived(const PipeWireEncodedStream::Packet &data)
{
    d->surfaces[0]->onPacketReceived(data);
}

void VideoStream::onFrameReceived(const PipeWireFrame &data)
{
    d->surfaces[0]->onFrameReceived(data);
}

bool VideoStream::openChannel()
{
    if (!d->gfxContext) {
        return false;
    }
    if (d->channelOpen) {
        return true;
    }

    if (!d->gfxContext->Open(d->gfxContext.get())) {
        qCWarning(KRDP) << "Failed to open RDPGFX dynamic channel";
        return false;
    }

    d->channelOpen = true;
    return true;
}

void VideoStream::resetLocalSurfaceState()
{
    for (auto &surfObj : d->surfaces) {
        auto &surface = surfObj->surface;
        if (surface.id != 0 && d->progressive) {
            progressive_delete_surface_context(d->progressive.get(), surface.id);
        }
        surface = Surface{};
        surfObj->awaitingH264KeyFrame = false;
    }
    d->extraGreeterSurfaceIds.clear();
    if (d->progressive) {
        if (!progressive_context_reset(d->progressive.get())) {
            qCWarning(KRDP) << "progressive_context_reset failed";
        }
    }
}

void VideoStream::destroySurface()
{
    for (auto &surfObj : d->surfaces) {
        auto &surface = surfObj->surface;
        if (surface.id == 0) {
            continue;
        }
        if (d->gfxContext && surface.codecContextId != 0) {
            RDPGFX_DELETE_ENCODING_CONTEXT_PDU deleteEncodingContextPdu = {};
            deleteEncodingContextPdu.surfaceId = surface.id;
            deleteEncodingContextPdu.codecContextId = surface.codecContextId;
            const UINT status = d->gfxContext->DeleteEncodingContext(d->gfxContext.get(), &deleteEncodingContextPdu);
            if (status != CHANNEL_RC_OK && status != CHANNEL_RC_NOT_INITIALIZED) {
                qCWarning(KRDP) << "DeleteEncodingContext failed" << status;
            }
        }
        if (d->gfxContext) {
            RDPGFX_DELETE_SURFACE_PDU deleteSurfacePdu = {};
            deleteSurfacePdu.surfaceId = surface.id;
            const UINT status = d->gfxContext->DeleteSurface(d->gfxContext.get(), &deleteSurfacePdu);
            if (status != CHANNEL_RC_OK && status != CHANNEL_RC_NOT_INITIALIZED) {
                qCWarning(KRDP) << "DeleteSurface failed" << status;
            }
        }
    }

    if (d->gfxContext) {
        for (const uint16_t extraId : d->extraGreeterSurfaceIds) {
            RDPGFX_DELETE_SURFACE_PDU deleteSurfacePdu = {};
            deleteSurfacePdu.surfaceId = extraId;
            (void)d->gfxContext->DeleteSurface(d->gfxContext.get(), &deleteSurfacePdu);
        }
    }

    resetLocalSurfaceState();
}

void VideoStream::performReset(int triggerMonitorIndex, QSize triggerSize)
{
    if (!d->gfxContext) {
        auto settings = d->session->rdpPeerContext()->settings;
        freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, triggerSize.width());
        freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, triggerSize.height());
        d->session->rdpPeerContext()->update->DesktopResize(d->session->rdpPeerContext());
        if (triggerMonitorIndex >= 0 && static_cast<size_t>(triggerMonitorIndex) < d->surfaces.size()) {
            d->surfaces[triggerMonitorIndex]->surface.size = triggerSize;
        }
        return;
    }

    destroySurface();
    for (auto &surfObj : d->surfaces) {
        surfObj->pendingReset.store(false, std::memory_order_release);
    }

    const auto mode = activeEncodingMode();
    const bool authenticated = d->session->isAuthenticated();
    const QList<RdpMonitor> requested = requestedMonitorLayout();

    if (mode == EncodingMode::Progressive && d->progressive) {
        if (!progressive_context_reset(d->progressive.get())) {
            qCWarning(KRDP) << "Failed to reset progressive codec context";
        }
    }

    // Case 1: Multi-surface authenticated desktop streaming (one PipeWire stream + RDPGFX surface per monitor).
    if (authenticated && d->surfaces.size() > 1) {
        QList<RdpMonitor> rawLayout;
        rawLayout.reserve(static_cast<qsizetype>(d->surfaces.size()));
        for (size_t i = 0; i < d->surfaces.size(); ++i) {
            auto &surfObj = *d->surfaces[i];
            QSize targetSz = (static_cast<int>(i) == triggerMonitorIndex && !triggerSize.isEmpty()) ? triggerSize : surfObj.size;
            if (targetSz.isEmpty()) {
                targetSz = surfObj.requestedSize;
            }
            if (targetSz.isEmpty()) {
                targetSz = QSize(1920, 1080);
            }
            RdpMonitor mon;
            mon.geometry = QRect(surfObj.outputOrigin, targetSz);
            mon.isPrimary = (static_cast<qsizetype>(i) < requested.size()) ? requested[static_cast<qsizetype>(i)].isPrimary : (i == 0);
            rawLayout.push_back(mon);
        }

        const QList<RdpMonitor> layout = normalizeMonitorLayout(rawLayout);
        const QRect bounds = monitorLayoutBoundingRect(layout);
        if (layout.size() != static_cast<qsizetype>(d->surfaces.size()) || bounds.isEmpty()) {
            qCWarning(KRDP) << "Invalid multi-monitor layout for ResetGraphics";
            return;
        }

        std::vector<MONITOR_DEF> monitorDefs(static_cast<size_t>(layout.size()));
        for (qsizetype i = 0; i < layout.size(); ++i) {
            const QRect &g = layout[i].geometry;
            monitorDefs[static_cast<size_t>(i)] = MONITOR_DEF{
                .left = g.left(),
                .top = g.top(),
                .right = g.left() + g.width(),
                .bottom = g.top() + g.height(),
                .flags = static_cast<UINT32>(layout[i].isPrimary ? MONITOR_PRIMARY : 0),
            };
        }

        RDPGFX_RESET_GRAPHICS_PDU resetGraphicsPdu = {};
        resetGraphicsPdu.width = static_cast<UINT32>(bounds.width());
        resetGraphicsPdu.height = static_cast<UINT32>(bounds.height());
        resetGraphicsPdu.monitorCount = static_cast<UINT32>(monitorDefs.size());
        resetGraphicsPdu.monitorDefArray = monitorDefs.data();
        UINT status = d->gfxContext->ResetGraphics(d->gfxContext.get(), &resetGraphicsPdu);
        if (status != CHANNEL_RC_OK) {
            qCWarning(KRDP) << "Multi-monitor ResetGraphics failed" << status << "bounds" << bounds << "monitors" << layout.size();
            return;
        }

        for (qsizetype i = 0; i < layout.size(); ++i) {
            auto &surfObj = *d->surfaces[static_cast<size_t>(i)];
            const QRect &g = layout[i].geometry;
            const uint16_t surfaceId = d->nextSurfaceId++;
            const uint32_t codecCtxId = (mode == EncodingMode::Progressive) ? static_cast<uint32_t>(i + 1) : 0;

            RDPGFX_CREATE_SURFACE_PDU createSurfacePdu = {};
            createSurfacePdu.width = static_cast<UINT16>(g.width());
            createSurfacePdu.height = static_cast<UINT16>(g.height());
            createSurfacePdu.surfaceId = surfaceId;
            createSurfacePdu.pixelFormat = GFX_PIXEL_FORMAT_XRGB_8888;
            status = d->gfxContext->CreateSurface(d->gfxContext.get(), &createSurfacePdu);
            if (status != CHANNEL_RC_OK) {
                qCWarning(KRDP) << "CreateSurface failed" << status << "surface" << surfaceId << "monitor" << i << "size" << g.size();
                destroySurface();
                return;
            }

            surfObj.outputOrigin = g.topLeft();
            surfObj.surface = Surface{
                .id = surfaceId,
                .codecContextId = codecCtxId,
                .size = g.size(),
                .origin = g.topLeft(),
            };

            if (mode == EncodingMode::Progressive && d->progressive) {
                if (progressive_create_surface_context(d->progressive.get(), surfaceId, g.width(), g.height()) < 0) {
                    qCWarning(KRDP) << "Failed to create progressive surface context for monitor" << i;
                    destroySurface();
                    return;
                }
            }

            RDPGFX_MAP_SURFACE_TO_OUTPUT_PDU mapPdu = {};
            mapPdu.surfaceId = surfaceId;
            mapPdu.outputOriginX = static_cast<UINT32>(g.x());
            mapPdu.outputOriginY = static_cast<UINT32>(g.y());
            status = d->gfxContext->MapSurfaceToOutput(d->gfxContext.get(), &mapPdu);
            if (status != CHANNEL_RC_OK) {
                qCWarning(KRDP) << "MapSurfaceToOutput failed" << status << "surface" << surfaceId << "origin" << g.topLeft();
                destroySurface();
                return;
            }

            surfObj.awaitingH264KeyFrame = (mode == EncodingMode::H264);

            // Replay cached IDR keyframe for sibling monitors whose screen is currently static
            // so ResetGraphics immediately paints all monitors instead of leaving static ones black.
            if (mode == EncodingMode::H264 && static_cast<int>(i) != triggerMonitorIndex && !surfObj.lastKeyFrameData.isEmpty()
                && surfObj.lastKeyFrameSize == g.size()) {
                VideoFrame replayFrame;
                replayFrame.monitorIndex = static_cast<int>(i);
                replayFrame.size = g.size();
                replayFrame.data = surfObj.lastKeyFrameData;
                replayFrame.isKeyFrame = true;
                sendFrameH264(replayFrame);
            }
        }

        qCInfo(KRDP) << "RDPGFX multi-monitor reset complete: monitors=" << layout.size() << "bounds=" << bounds.size()
                     << "mode=" << (mode ? encodingModeName(*mode) : QStringLiteral("unset")) << "quality=" << int(d->quality);
        return;
    }

    // Case 2: Pre-auth InBandGreeter with a multi-monitor client — advertise all client monitors,
    // map the greeter surface onto the primary monitor, and solid-fill secondary monitors cleanly.
    if (!authenticated && requested.size() > 1) {
        QList<RdpMonitor> greeterLayout = requested;
        qsizetype primaryIdx = 0;
        for (qsizetype i = 0; i < greeterLayout.size(); ++i) {
            if (greeterLayout[i].isPrimary) {
                primaryIdx = i;
                break;
            }
        }
        greeterLayout[primaryIdx].geometry.setSize(triggerSize);
        greeterLayout = normalizeMonitorLayout(greeterLayout);
        const QRect bounds = monitorLayoutBoundingRect(greeterLayout);

        if (greeterLayout.size() > 1 && !bounds.isEmpty()) {
            std::vector<MONITOR_DEF> monitorDefs(static_cast<size_t>(greeterLayout.size()));
            for (qsizetype i = 0; i < greeterLayout.size(); ++i) {
                const QRect &g = greeterLayout[i].geometry;
                if (greeterLayout[i].isPrimary) {
                    primaryIdx = i;
                }
                monitorDefs[static_cast<size_t>(i)] = MONITOR_DEF{
                    .left = g.left(),
                    .top = g.top(),
                    .right = g.left() + g.width(),
                    .bottom = g.top() + g.height(),
                    .flags = static_cast<UINT32>(greeterLayout[i].isPrimary ? MONITOR_PRIMARY : 0),
                };
            }

            RDPGFX_RESET_GRAPHICS_PDU resetPdu = {};
            resetPdu.width = static_cast<UINT32>(bounds.width());
            resetPdu.height = static_cast<UINT32>(bounds.height());
            resetPdu.monitorCount = static_cast<UINT32>(monitorDefs.size());
            resetPdu.monitorDefArray = monitorDefs.data();
            if (d->gfxContext->ResetGraphics(d->gfxContext.get(), &resetPdu) == CHANNEL_RC_OK) {
                const QRect &primRect = greeterLayout[primaryIdx].geometry;
                const uint16_t primSurfaceId = d->nextSurfaceId++;
                RDPGFX_CREATE_SURFACE_PDU createPdu = {};
                createPdu.width = static_cast<UINT16>(primRect.width());
                createPdu.height = static_cast<UINT16>(primRect.height());
                createPdu.surfaceId = primSurfaceId;
                createPdu.pixelFormat = GFX_PIXEL_FORMAT_XRGB_8888;
                if (d->gfxContext->CreateSurface(d->gfxContext.get(), &createPdu) == CHANNEL_RC_OK) {
                    d->surfaces[0]->surface = Surface{
                        .id = primSurfaceId,
                        .codecContextId = mode == EncodingMode::Progressive ? ProgressiveCodecContextId : 0,
                        .size = primRect.size(),
                        .origin = primRect.topLeft(),
                    };
                    if (mode == EncodingMode::Progressive && d->progressive) {
                        (void)progressive_create_surface_context(d->progressive.get(), primSurfaceId, primRect.width(), primRect.height());
                    }
                    RDPGFX_MAP_SURFACE_TO_OUTPUT_PDU mapPdu = {};
                    mapPdu.surfaceId = primSurfaceId;
                    mapPdu.outputOriginX = static_cast<UINT32>(primRect.x());
                    mapPdu.outputOriginY = static_cast<UINT32>(primRect.y());
                    (void)d->gfxContext->MapSurfaceToOutput(d->gfxContext.get(), &mapPdu);

                    for (qsizetype i = 0; i < greeterLayout.size(); ++i) {
                        if (i == primaryIdx) {
                            continue;
                        }
                        const QRect &sec = greeterLayout[i].geometry;
                        const uint16_t secId = d->nextSurfaceId++;
                        RDPGFX_CREATE_SURFACE_PDU secCreate = {};
                        secCreate.width = static_cast<UINT16>(sec.width());
                        secCreate.height = static_cast<UINT16>(sec.height());
                        secCreate.surfaceId = secId;
                        secCreate.pixelFormat = GFX_PIXEL_FORMAT_XRGB_8888;
                        if (d->gfxContext->CreateSurface(d->gfxContext.get(), &secCreate) == CHANNEL_RC_OK) {
                            d->extraGreeterSurfaceIds.push_back(secId);
                            RDPGFX_MAP_SURFACE_TO_OUTPUT_PDU secMap = {};
                            secMap.surfaceId = secId;
                            secMap.outputOriginX = static_cast<UINT32>(sec.x());
                            secMap.outputOriginY = static_cast<UINT32>(sec.y());
                            (void)d->gfxContext->MapSurfaceToOutput(d->gfxContext.get(), &secMap);
                            if (d->gfxContext->SolidFill) {
                                RECTANGLE_16 fillRect{0, 0, static_cast<UINT16>(sec.width()), static_cast<UINT16>(sec.height())};
                                RDPGFX_SOLID_FILL_PDU fillPdu = {};
                                fillPdu.surfaceId = secId;
                                fillPdu.fillPixel = RDPGFX_COLOR32{.B = 0x1f, .G = 0x16, .R = 0x12, .XA = 0xff};
                                fillPdu.fillRectCount = 1;
                                fillPdu.fillRects = &fillRect;
                                (void)d->gfxContext->SolidFill(d->gfxContext.get(), &fillPdu);
                            }
                        }
                    }

                    d->surfaces[0]->awaitingH264KeyFrame = (mode == EncodingMode::H264);
                    qCInfo(KRDP) << "RDPGFX multi-monitor greeter surface reset complete: monitors=" << greeterLayout.size()
                                 << "primarySurface=" << primSurfaceId << "primaryRect=" << primRect;
                    return;
                }
            }
        }
    }

    // Case 3: Single surface (either single-monitor or composite workspace matching requested monitor bounds).
    auto &surfObj = *d->surfaces[0];
    std::vector<MONITOR_DEF> monitorDefs;
    if (authenticated && requested.size() > 1 && monitorLayoutBoundingRect(requested).size() == triggerSize) {
        monitorDefs.reserve(static_cast<size_t>(requested.size()));
        for (const auto &m : requested) {
            monitorDefs.push_back(MONITOR_DEF{
                .left = m.geometry.left(),
                .top = m.geometry.top(),
                .right = m.geometry.left() + m.geometry.width(),
                .bottom = m.geometry.top() + m.geometry.height(),
                .flags = static_cast<UINT32>(m.isPrimary ? MONITOR_PRIMARY : 0),
            });
        }
    } else {
        monitorDefs.push_back(MONITOR_DEF{
            .left = 0,
            .top = 0,
            .right = triggerSize.width(),
            .bottom = triggerSize.height(),
            .flags = MONITOR_PRIMARY,
        });
    }

    RDPGFX_RESET_GRAPHICS_PDU resetGraphicsPdu = {};
    resetGraphicsPdu.width = triggerSize.width();
    resetGraphicsPdu.height = triggerSize.height();
    resetGraphicsPdu.monitorCount = static_cast<UINT32>(monitorDefs.size());
    resetGraphicsPdu.monitorDefArray = monitorDefs.data();
    UINT status = d->gfxContext->ResetGraphics(d->gfxContext.get(), &resetGraphicsPdu);
    if (status != CHANNEL_RC_OK) {
        qCWarning(KRDP) << "ResetGraphics failed" << status << "for size" << triggerSize;
        return;
    }

    RDPGFX_CREATE_SURFACE_PDU createSurfacePdu = {};
    createSurfacePdu.width = triggerSize.width();
    createSurfacePdu.height = triggerSize.height();
    const uint16_t surfaceId = d->nextSurfaceId++;
    createSurfacePdu.surfaceId = surfaceId;
    createSurfacePdu.pixelFormat = GFX_PIXEL_FORMAT_XRGB_8888;
    status = d->gfxContext->CreateSurface(d->gfxContext.get(), &createSurfacePdu);
    if (status != CHANNEL_RC_OK) {
        qCWarning(KRDP) << "CreateSurface failed" << status << "surface" << surfaceId << "size" << triggerSize;
        return;
    }

    surfObj.surface = Surface{
        .id = surfaceId,
        .codecContextId = mode == EncodingMode::Progressive ? ProgressiveCodecContextId : 0,
        .size = triggerSize,
        .origin = QPoint(0, 0),
    };

    if (mode == EncodingMode::Progressive && d->progressive) {
        if (progressive_create_surface_context(d->progressive.get(), surfaceId, triggerSize.width(), triggerSize.height()) < 0) {
            qCWarning(KRDP) << "Failed to create progressive surface context";
            destroySurface();
            return;
        }
    }

    RDPGFX_MAP_SURFACE_TO_OUTPUT_PDU mapSurfaceToOutputPdu = {};
    mapSurfaceToOutputPdu.outputOriginX = 0;
    mapSurfaceToOutputPdu.outputOriginY = 0;
    mapSurfaceToOutputPdu.surfaceId = surfaceId;
    status = d->gfxContext->MapSurfaceToOutput(d->gfxContext.get(), &mapSurfaceToOutputPdu);
    if (status != CHANNEL_RC_OK) {
        qCWarning(KRDP) << "MapSurfaceToOutput failed" << status << "surface" << surfaceId;
        destroySurface();
        return;
    }

    surfObj.awaitingH264KeyFrame = (mode == EncodingMode::H264);

    qCInfo(KRDP) << "RDPGFX surface reset complete: surfaceId=" << surfaceId << "size=" << triggerSize << "monitors=" << monitorDefs.size()
                 << "mode=" << (mode ? encodingModeName(*mode) : QStringLiteral("unset")) << "quality=" << int(d->quality) << "adaptive=" << d->adaptiveQuality;
}

double VideoStream::effectiveProducerFps()
{
    // Producer rate = frames entering krdp from the source/encoder callbacks. It is measured
    // upstream of the send window, so sizing the window from it cannot feed back into itself
    // (unlike client-decoded FPS). Invariant: producedFrames is written from frame callbacks;
    // the smoothing state is touched only here (updateInFlightWindow() is the sole caller, one
    // rttChanged connection, so no lock is needed). All returns are clamped to a bootstrap/
    // stop-and-wait floor (MinimumWindowFrameRate), and to the requested rate when it is above
    // that floor (so a very low requested rate yields the floor, not less).
    const double requested = d->requestedFrameRate.load();
    const double ceiling = std::max(MinimumWindowFrameRate, requested);
    const auto clampFps = [&](double f) {
        return std::clamp(f, MinimumWindowFrameRate, ceiling);
    };

    const auto now = clk::steady_clock::now();
    const uint64_t total = d->producedFrames.load(std::memory_order_relaxed);
    if (d->lastProducerRateUpdate == clk::steady_clock::time_point{}) {
        d->lastProducerRateUpdate = now;
        d->lastProducedFrames = total;
        // Optimistic bootstrap: seed from the requested rate so the initial full-screen
        // burst gets a usable window immediately; the EWMA converges down to the measured
        // producer rate as frames arrive.
        d->smoothedProducerFps = clampFps(requested);
        return d->smoothedProducerFps;
    }
    const double elapsedSec = clk::duration<double>(now - d->lastProducerRateUpdate).count();
    const uint64_t delta = total - d->lastProducedFrames;
    d->lastProducerRateUpdate = now;
    d->lastProducedFrames = total;
    if (elapsedSec <= 0.0 || delta == 0) {
        return clampFps(d->smoothedProducerFps); // idle: hold last active rate, do not shrink
    }
    const double instantFps = double(delta) / elapsedSec;
    d->smoothedProducerFps = d->smoothedProducerFps * (1.0 - ProducerFpsEwmaAlpha) + instantFps * ProducerFpsEwmaAlpha;
    return clampFps(d->smoothedProducerFps);
}

void VideoStream::updateInFlightWindow()
{
    // A stalled VMConnect client should not increase the local transport's frame window.
    if (d->session->isVmConnectMode()) {
        return;
    }

    // Size the in-flight window from the bandwidth-delay product: how many produced frames fit
    // within the round-trip time. averageRTT() is already windowed; we smooth it a second time
    // (EWMA) so transient RTT spikes do not immediately inflate the submission window, and floor
    // the smoothed value at the session-minimum RTT so the window never drops below the path's
    // BDP (which would collapse high-RTT throughput). Producer FPS is measured from frames
    // entering krdp; averageRTT() is published via atomics; both are safe to read here. The RTT
    // smoothing state is updated only from here, which the rttChanged connection invokes serially,
    // so no lock is needed. Falls back to the fixed floor until a valid RTT is known.
    const double fps = effectiveProducerFps();
    const double rttMs = clk::duration<double, std::milli>(d->session->networkDetection()->averageRTT()).count();
    qsizetype window = MaximumInFlightFrames;
    if (rttMs >= MinimumValidRttMs && rttMs < MaximumValidRttMs) {
        if (!d->hasBaseRtt || rttMs < d->baseRttMs) {
            d->baseRttMs = rttMs;
            d->hasBaseRtt = true;
        }
        if (!d->hasSmoothedRtt) {
            d->smoothedRttMs = rttMs;
            d->hasSmoothedRtt = true;
        } else {
            d->smoothedRttMs = (1.0 - RttEwmaAlpha) * d->smoothedRttMs + RttEwmaAlpha * rttMs;
        }
        const double effectiveRttMs = std::max(d->baseRttMs, d->smoothedRttMs);
        const double rttSec = effectiveRttMs / 1000.0;
        const qsizetype bdp = qsizetype(std::ceil(fps * rttSec * InFlightGain));
        const qsizetype cap = std::max<qsizetype>(MaximumInFlightFrames, qsizetype(std::ceil(fps * LatencyBudgetSec)));
        window = std::clamp(bdp, qsizetype(MaximumInFlightFrames), cap);
    }
    d->maxInFlight.store(window);
}

void VideoStream::updateAdaptiveQuality()
{
    if (!d->adaptiveQuality || activeEncodingMode() != EncodingMode::H264) {
        return;
    }

    const quint32 goodputKbit = d->session->networkDetection()->bandwidth();
    if (goodputKbit == 0) {
        return;
    }

    const auto now = clk::system_clock::now();
    if (now - d->lastQualityUpdate < QualityUpdateInterval) {
        return;
    }

    const int fps = std::max(1, d->requestedFrameRate.load());
    double pixels = 0.0;
    for (const auto &surf : d->surfaces) {
        pixels += double(surf->size.width()) * double(surf->size.height());
    }
    if (pixels <= 0.0) {
        return;
    }
    const double fullKbit = fullQualityKbit(pixels);

    const int hi = std::max(int(d->qualityCap), MinAdaptiveQuality);
    int target = std::clamp(int(std::lround(goodputKbit / fullKbit * 100.0)), MinAdaptiveQuality, hi);

    const auto avg = clk::duration_cast<clk::milliseconds>(d->session->networkDetection()->averageRTT());
    const auto min = clk::duration_cast<clk::milliseconds>(d->session->networkDetection()->minimumRTT());
    const bool congested = min.count() > 0 && avg.count() > min.count() * 3 / 2;
    if (congested) {
        target = std::clamp(int(d->quality) - QualityStepDown, MinAdaptiveQuality, target);
    }

    int next = d->quality;
    if (target < next) {
        next = std::max(target, next - QualityStepDown);
    } else if (target > next && !congested) {
        next = std::min(target, next + QualityStepUp);
    }

    if (next == int(d->quality)) {
        return;
    }

    d->lastQualityUpdate = now;
    d->quality = quint8(next);
    applyQuality();
    qCDebug(KRDP) << "Adaptive quality ->" << d->quality << "(target" << target << "cap" << d->qualityCap << "goodput" << goodputKbit << "kbit/s, fps" << fps
                  << (congested ? ", congested" : "") << ")";
}

bool VideoStream::hasInFlightCapacity() const
{
    std::lock_guard lock(d->pendingFramesMutex);
    return d->pendingFrames.size() < d->maxInFlight.load();
}

void VideoStream::sendFrame(const VideoFrame &frame)
{
    auto peer = d->session->rdpPeer();
    if (peer->IsWriteBlocked && peer->IsWriteBlocked(peer)) {
        // Preserve the frame if nothing newer has arrived so greeter redraws aren't silently lost.
        {
            std::lock_guard lock(d->frameQueueMutex);
            if (d->frameQueue.isEmpty()) {
                d->frameQueue.prepend(frame);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return;
    }

    {
        std::lock_guard gfxLock(d->gfxMutex);
        if (!d->gfxContext || !d->capsConfirmed.load(std::memory_order_acquire)) {
            return;
        }

        const int idx = frame.monitorIndex;
        if (idx < 0 || static_cast<size_t>(idx) >= d->surfaces.size()) {
            return;
        }
        auto &targetSurf = *d->surfaces[static_cast<size_t>(idx)];
        bool anyReset =
            targetSurf.pendingReset.exchange(false, std::memory_order_acq_rel) || targetSurf.surface.id == 0 || targetSurf.surface.size != frame.size;
        if (!anyReset) {
            for (const auto &s : d->surfaces) {
                if (s->pendingReset.load(std::memory_order_acquire) || s->surface.id == 0) {
                    anyReset = true;
                    break;
                }
            }
        }
        if (anyReset) {
            performReset(idx, frame.size);
        }

        const auto mode = activeEncodingMode();
        if (mode == EncodingMode::H264) {
            sendFrameH264(frame);
        } else if (mode == EncodingMode::Progressive) {
            sendFrameProgressive(frame);
        }
    }

    QMetaObject::invokeMethod(this, &VideoStream::updateBackpressure, Qt::QueuedConnection);
}

void VideoStream::sendFrameH264(const VideoFrame &frame)
{
    if (frame.data.isEmpty() || frame.monitorIndex < 0 || static_cast<size_t>(frame.monitorIndex) >= d->surfaces.size()) {
        return;
    }

    auto &targetSurf = *d->surfaces[static_cast<size_t>(frame.monitorIndex)];
    if (targetSurf.surface.id == 0) {
        qCWarning(KRDP) << "No graphics surface available for H264 frame submission on monitor" << frame.monitorIndex;
        return;
    }

    if (targetSurf.awaitingH264KeyFrame) {
        if (!frame.isKeyFrame) {
            qCDebug(KRDP) << "Skipping non-keyframe H.264 packet on freshly reset surface" << targetSurf.surface.id;
            return;
        }
        targetSurf.awaitingH264KeyFrame = false;
    }

    const uint32_t frameId = d->frameId++;
    if (d->frameId == 0) {
        d->frameId = 1;
    }

    {
        std::lock_guard lock(d->pendingFramesMutex);
        if (!d->frameAcknowledgementSuspended) {
            d->pendingFrames.insert(frameId);
        }
    }

    RDPGFX_START_FRAME_PDU startFramePdu;
    RDPGFX_END_FRAME_PDU endFramePdu;

    auto now = QDateTime::currentDateTimeUtc().time();
    startFramePdu.timestamp = now.hour() << 22 | now.minute() << 16 | now.second() << 10 | now.msec();

    startFramePdu.frameId = frameId;
    endFramePdu.frameId = frameId;

    RDPGFX_SURFACE_COMMAND surfaceCommand;
    surfaceCommand.surfaceId = targetSurf.surface.id;
    surfaceCommand.codecId = RDPGFX_CODECID_AVC420;
    surfaceCommand.contextId = 0;
    surfaceCommand.format = PIXEL_FORMAT_BGRX32;
    surfaceCommand.left = 0;
    surfaceCommand.top = 0;
    surfaceCommand.right = frame.size.width();
    surfaceCommand.bottom = frame.size.height();
    surfaceCommand.width = frame.size.width();
    surfaceCommand.height = frame.size.height();
    surfaceCommand.length = 0;
    surfaceCommand.data = nullptr;

    RDPGFX_AVC420_BITMAP_STREAM avcStream;
    surfaceCommand.extra = &avcStream;

    avcStream.data = (BYTE *)frame.data.data();
    avcStream.length = frame.data.length();

    avcStream.meta.numRegionRects = 1;
    auto rects = std::make_unique<RECTANGLE_16[]>(1);
    rects[0].left = 0;
    rects[0].top = 0;
    rects[0].right = frame.size.width();
    rects[0].bottom = frame.size.height();
    avcStream.meta.regionRects = rects.get();
    auto qualities = std::make_unique<RDPGFX_H264_QUANT_QUALITY[]>(1);
    avcStream.meta.quantQualityVals = qualities.get();
    qualities[0].qp = 22;
    qualities[0].p = 0;
    qualities[0].qualityVal = 100;

    const UINT startStatus = d->gfxContext->StartFrame(d->gfxContext.get(), &startFramePdu);
    if (startStatus != CHANNEL_RC_OK) {
        qCWarning(KRDP) << "StartFrame failed" << startStatus << "frameId" << frameId;
        std::lock_guard lock(d->pendingFramesMutex);
        d->pendingFrames.remove(frameId);
        return;
    }

    const UINT commandStatus = d->gfxContext->SurfaceCommand(d->gfxContext.get(), &surfaceCommand);
    if (commandStatus != CHANNEL_RC_OK) {
        qCWarning(KRDP) << "SurfaceCommand failed" << commandStatus << "frameId" << frameId << "surface" << targetSurf.surface.id << "encodedBytes"
                        << frame.data.size();
    }

    const UINT endStatus = d->gfxContext->EndFrame(d->gfxContext.get(), &endFramePdu);
    if (endStatus != CHANNEL_RC_OK) {
        qCWarning(KRDP) << "EndFrame failed" << endStatus << "frameId" << frameId;
        std::lock_guard lock(d->pendingFramesMutex);
        d->pendingFrames.remove(frameId);
        return;
    }

    d->framesSent++;
}

void VideoStream::sendFrameProgressive(const VideoFrame &frame)
{
    if (frame.image.isNull() || frame.monitorIndex < 0 || static_cast<size_t>(frame.monitorIndex) >= d->surfaces.size()) {
        return;
    }

    auto &targetSurf = *d->surfaces[static_cast<size_t>(frame.monitorIndex)];
    if (targetSurf.surface.id == 0) {
        qCWarning(KRDP) << "No graphics surface available for progressive frame submission on monitor" << frame.monitorIndex;
        return;
    }

    QImage image = frame.image.convertToFormat(QImage::Format_RGB32);
    const QRect frameRect(QPoint(0, 0), image.size());
    auto invalidRegion = toRegion16(frame.damage, frameRect);
    if (!invalidRegion) {
        qCWarning(KRDP) << "Failed to build invalid region for progressive frame";
        return;
    }

    BYTE *encodedData = nullptr;
    UINT32 encodedSize = 0;
    const UINT32 rectCount = region16_n_rects(&*invalidRegion);
    const int compressionStatus = progressive_compress(d->progressive.get(),
                                                       image.constBits(),
                                                       image.sizeInBytes(),
                                                       PIXEL_FORMAT_BGRX32,
                                                       image.width(),
                                                       image.height(),
                                                       image.bytesPerLine(),
                                                       &*invalidRegion,
                                                       &encodedData,
                                                       &encodedSize);
    if (compressionStatus < 0 || !encodedData || encodedSize == 0) {
        region16_uninit(&*invalidRegion);
        qCWarning(KRDP) << "Failed to compress progressive frame"
                        << "status" << compressionStatus << "rects" << rectCount << "size" << frame.size;
        return;
    }

    const uint32_t frameId = d->frameId++;
    if (d->frameId == 0) {
        d->frameId = 1;
    }

    qsizetype pendingCount = 0;
    {
        std::lock_guard lock(d->pendingFramesMutex);
        if (!d->frameAcknowledgementSuspended) {
            d->pendingFrames.insert(frameId);
        }
        pendingCount = d->pendingFrames.size();
    }

    RDPGFX_START_FRAME_PDU startFramePdu;
    RDPGFX_END_FRAME_PDU endFramePdu;

    auto now = QDateTime::currentDateTimeUtc().time();
    startFramePdu.timestamp = now.hour() << 22 | now.minute() << 16 | now.second() << 10 | now.msec();

    startFramePdu.frameId = frameId;
    endFramePdu.frameId = frameId;

    const RECTANGLE_16 *extents = region16_extents(&*invalidRegion);

    RDPGFX_SURFACE_COMMAND surfaceCommand;
    surfaceCommand.surfaceId = targetSurf.surface.id;
    surfaceCommand.codecId = RDPGFX_CODECID_CAPROGRESSIVE;
    surfaceCommand.contextId = targetSurf.surface.codecContextId;
    surfaceCommand.format = PIXEL_FORMAT_BGRX32;
    surfaceCommand.left = extents->left;
    surfaceCommand.top = extents->top;
    surfaceCommand.right = extents->right;
    surfaceCommand.bottom = extents->bottom;
    surfaceCommand.width = frame.size.width();
    surfaceCommand.height = frame.size.height();
    surfaceCommand.length = encodedSize;
    surfaceCommand.data = encodedData;
    surfaceCommand.extra = nullptr;

    const UINT status = d->gfxContext->SurfaceFrameCommand(d->gfxContext.get(), &surfaceCommand, &startFramePdu, &endFramePdu);
    if (status != CHANNEL_RC_OK) {
        qCWarning(KRDP) << "SurfaceFrameCommand failed" << status << "frameId" << frameId << "surface" << targetSurf.surface.id << "encodedBytes" << encodedSize
                        << "damageRects" << rectCount;
        std::lock_guard lock(d->pendingFramesMutex);
        d->pendingFrames.remove(frameId);
    } else {
        d->framesSent++;
        if (d->framesSent <= 10) {
            qCInfo(KRDP) << "RDPGFX Progressive frame sent #" << d->framesSent << "frameId=" << frameId << "surfaceId=" << targetSurf.surface.id
                         << "size=" << frame.size << "encodedBytes=" << encodedSize << "pendingCount=" << pendingCount;
        } else {
            qCDebug(KRDP) << "RDPGFX Progressive frame sent #" << d->framesSent << "frameId=" << frameId << "surfaceId=" << targetSurf.surface.id
                          << "size=" << frame.size << "encodedBytes=" << encodedSize << "pendingCount=" << pendingCount;
        }
    }

    region16_uninit(&*invalidRegion);
}

void VideoStream::updateBackpressure()
{
    std::vector<qsizetype> counts(d->surfaces.size(), 0);
    {
        std::lock_guard lock(d->frameQueueMutex);
        for (const auto &queued : std::as_const(d->frameQueue)) {
            if (queued.monitorIndex >= 0 && static_cast<size_t>(queued.monitorIndex) < counts.size()) {
                counts[static_cast<size_t>(queued.monitorIndex)]++;
            }
        }
    }

    for (size_t i = 0; i < d->surfaces.size(); ++i) {
        auto &enc = d->surfaces[i]->encodedStream;
        if (!enc) {
            continue;
        }
        const bool encodingPaused = enc->encoderPaused();
        if (!encodingPaused && counts[i] > HighQueueCount) {
            qCDebug(KRDP) << "Encoder backpressure activated on monitor" << i << counts[i];
            enc->setEncoderPaused(true);
        } else if (encodingPaused && counts[i] < LowQueueCount) {
            qCDebug(KRDP) << "Encoder backpressure released on monitor" << i << counts[i];
            enc->setEncoderPaused(false);
        }
    }
}
}

#include "moc_VideoStream.cpp"
