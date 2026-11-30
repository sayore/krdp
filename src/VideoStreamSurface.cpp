// SPDX-FileCopyrightText: 2026 David Edmundson <kde@davidedmundson.co.uk>
// SPDX-FileCopyrightText: 2023 Arjen Hiemstra <ahiemstra@heimr.nl>
//
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoStreamSurface.h"

#include <chrono>
#include <unistd.h>

#include "krdp_logging.h"

namespace KRdp
{

namespace clk = std::chrono;

VideoStreamSurface::VideoStreamSurface(VideoStream *stream, int index)
    : QObject(stream)
    , monitorIndex(index)
    , m_stream(stream)
{
}

VideoStreamSurface::~VideoStreamSurface()
{
    if (encodedStream) {
        encodedStream->stop();
        encodedStream.reset();
    }
    if (sourceStream) {
        sourceStream->stopStreaming();
        sourceStream.reset();
    }
    if (pipeWireFd >= 0) {
        ::close(pipeWireFd);
        pipeWireFd = -1;
    }
}

void VideoStreamSurface::setActiveEncodingMode(VideoStream::EncodingMode mode, quint8 quality, int requestedFrameRate)
{
    lastQuality = quality;
    if (encodedStream) {
        encodedStream->stop();
        encodedStream.reset();
    }
    if (sourceStream) {
        sourceStream->stopStreaming();
        sourceStream.reset();
    }

    if (mode == VideoStream::EncodingMode::H264) {
        encodedStream = std::make_unique<PipeWireEncodedStream>();
        encodedStream->setEncodingPreference(PipeWireBaseEncodedStream::EncodingPreference::Speed);
        encodedStream->setColorRange(PipeWireBaseEncodedStream::ColorRange::Full);
        encodedStream->setEncoder(PipeWireEncodedStream::H264Baseline);
        encodedStream->setQuality(quality);
        encodedStream->setMaxFramerate(requestedFrameRate, 1);
        // Keep the pre-encoder buffer tight (4 frames vs KPipeWire's 50-frame default)
        // so bursty motion drops stale unencoded frames immediately instead of building ~1s lag.
        encodedStream->setMaxPendingFrames(4);
        if (requestedSize.isValid()) {
            encodedStream->setRequestedSize(requestedSize);
            if (size.isEmpty()) {
                size = requestedSize;
            }
        }

        QObject::connect(encodedStream.get(), &PipeWireEncodedStream::newPacket, this, [this](const auto &packet) {
            onPacketReceived(packet);
        });
        QObject::connect(encodedStream.get(), &PipeWireEncodedStream::sizeChanged, this, [this](const QSize &newSize) {
            size = newSize;
            m_stream->onSurfaceSizeChanged(monitorIndex, newSize);
        });
        QObject::connect(encodedStream.get(), &PipeWireEncodedStream::cursorChanged, m_stream, &VideoStream::cursorChanged);
        if (nodeId != 0) {
            encodedStream->setObjectSerial(objectSerial);
            encodedStream->setNodeId(nodeId);
            if (pipeWireFd >= 0) {
                const int dupFd = ::dup(pipeWireFd);
                if (dupFd >= 0) {
                    encodedStream->setFd(dupFd);
                }
            }
        }
        if (m_stream->streamingEnabled() && nodeId != 0) {
            encodedStream->start();
        }
    } else {
        sourceStream = std::make_unique<PipeWireSourceStream>();
        sourceStream->setAllowDmaBuf(true);
        sourceStream->setDamageEnabled(true);
        sourceStream->setMaxFramerate({static_cast<quint32>(requestedFrameRate), 1});
        if (requestedSize.isValid()) {
            sourceStream->setRequestedSize(requestedSize);
        }
        QObject::connect(
            sourceStream.get(),
            &PipeWireSourceStream::frameReceived,
            this,
            [this](const auto &frame) {
                onFrameReceived(frame);
            },
            Qt::QueuedConnection);
        QObject::connect(sourceStream.get(), &PipeWireSourceStream::streamParametersChanged, this, [this]() {
            size = sourceStream->size();
            m_stream->onSurfaceSizeChanged(monitorIndex, size);
        });
        QObject::connect(
            sourceStream.get(),
            &PipeWireSourceStream::frameReceived,
            this,
            [this](const PipeWireFrame &frame) {
                if (frame.cursor) {
                    Q_EMIT m_stream->cursorChanged(*frame.cursor);
                }
            },
            Qt::QueuedConnection);

        if (nodeId != 0 && pipeWireFd >= 0) {
            const int dupFd = ::dup(pipeWireFd);
            bool created = false;
            if (dupFd >= 0) {
                if (objectSerial != quint64(-1)) {
                    created = sourceStream->createStream(objectSerial, dupFd);
                } else {
                    created = sourceStream->createStream(nodeId, dupFd);
                }
                if (!created) {
                    ::close(dupFd);
                }
            }
            if (!created) {
                qCWarning(KRDP) << "Could not create PipeWire source stream" << sourceStream->error();
                m_stream->failVideoInitialization();
                return;
            }
            size = sourceStream->size();
            m_stream->onSurfaceSizeChanged(monitorIndex, size);
            sourceStream->setActive(m_stream->streamingEnabled());
        }
    }
}

void VideoStreamSurface::queueFrame(const VideoFrame &frame)
{
    m_stream->queueFrame(frame);
}

void VideoStreamSurface::setStreamingEnabled(bool enabled)
{
    if (encodedStream) {
        if (enabled && nodeId != 0) {
            if (encodedStream->state() == PipeWireBaseEncodedStream::Paused) {
                encodedStream->resume();
            } else if (!encodedStream->isActive() && encodedStream->state() == PipeWireBaseEncodedStream::Idle) {
                encodedStream->start();
            }
        } else if (!enabled) {
            encodedStream->pause();
        }
    }
    if (sourceStream && nodeId != 0) {
        sourceStream->setActive(enabled);
    }
}

void VideoStreamSurface::setVideoQuality(quint8 quality)
{
    lastQuality = quality;
    if (encodedStream) {
        encodedStream->setQuality(quality);
    }
}

void VideoStreamSurface::setRequestedSize(const QSize &newSize)
{
    if (newSize.isEmpty()) {
        return;
    }
    requestedSize = newSize;
    if (encodedStream) {
        encodedStream->setRequestedSize(newSize);
        encodedStream->setQuality(lastQuality);
    }
    if (sourceStream) {
        sourceStream->setRequestedSize(newSize);
    }
}

void VideoStreamSurface::setPipeWireSource(quint32 newNodeId, quint64 newObjectSerial, int fd)
{
    if (pipeWireFd >= 0 && pipeWireFd != fd) {
        ::close(pipeWireFd);
    }
    nodeId = newNodeId;
    objectSerial = newObjectSerial;
    pipeWireFd = fd;

    if (encodedStream) {
        encodedStream->setObjectSerial(objectSerial);
        encodedStream->setNodeId(nodeId);
        if (pipeWireFd >= 0) {
            const int dupFd = ::dup(pipeWireFd);
            if (dupFd >= 0) {
                encodedStream->setFd(dupFd);
            }
        }
        if (m_stream->streamingEnabled() && nodeId != 0) {
            encodedStream->start();
        }
    }

    if (!sourceStream) {
        return;
    }

    bool created = false;
    const int streamFd = pipeWireFd >= 0 ? ::dup(pipeWireFd) : -1;
    if (objectSerial != quint64(-1)) {
        created = sourceStream->createStream(objectSerial, streamFd >= 0 ? streamFd : 0);
    } else {
        created = sourceStream->createStream(nodeId, streamFd >= 0 ? streamFd : 0);
    }

    if (!created) {
        if (streamFd >= 0) {
            ::close(streamFd);
        }
        qCWarning(KRDP) << "Could not create PipeWire source stream" << sourceStream->error();
        m_stream->failVideoInitialization();
        return;
    }

    size = sourceStream->size();
    m_stream->onSurfaceSizeChanged(monitorIndex, size);
    sourceStream->setActive(m_stream->streamingEnabled());
}

void VideoStreamSurface::onPacketReceived(const PipeWireEncodedStream::Packet &data)
{
    const QSize effectiveSize = !size.isEmpty() ? size : requestedSize;
    if (effectiveSize.isEmpty()) {
        return;
    }
    if (data.isKeyFrame() && !data.data().isEmpty()) {
        lastKeyFrameData = data.data();
        lastKeyFrameSize = effectiveSize;
    }
    VideoFrame frameData;
    frameData.monitorIndex = monitorIndex;
    frameData.size = effectiveSize;
    frameData.data = data.data();
    frameData.isKeyFrame = data.isKeyFrame();
    queueFrame(frameData);
}

void VideoStreamSurface::onFrameReceived(const PipeWireFrame &data)
{
    VideoFrame frameData;
    frameData.monitorIndex = monitorIndex;
    frameData.size = data.dataFrame ? data.dataFrame->size : QSize(data.dmabuf ? data.dmabuf->width : 0, data.dmabuf ? data.dmabuf->height : 0);
    frameData.damage = data.damage.value_or(QRegion(QRect(QPoint(0, 0), frameData.size)));
    if (data.presentationTimestamp) {
        frameData.presentationTimeStamp = clk::system_clock::time_point(clk::duration_cast<clk::microseconds>(*data.presentationTimestamp));
    }

    if (data.dataFrame) {
        frameData.image = data.dataFrame->toImage().convertToFormat(QImage::Format_RGB32);
    } else if (data.dmabuf) {
        QImage image(frameData.size, QImage::Format_RGBA8888_Premultiplied);
        if (!dmaBufHandler.downloadFrame(image, data)) {
            qCWarning(KRDP) << "Failed to download DMA-BUF frame";
            return;
        }
        frameData.image = std::move(image);
    } else {
        qCWarning(KRDP) << "PipeWire frame did not contain usable image data";
        return;
    }

    queueFrame(frameData);
}
}
