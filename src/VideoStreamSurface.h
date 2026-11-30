// SPDX-FileCopyrightText: 2026 David Edmundson <kde@davidedmundson.co.uk>
// SPDX-FileCopyrightText: 2023 Arjen Hiemstra <ahiemstra@heimr.nl>
//
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <memory>

#include <DmaBufHandler>
#include <PipeWireEncodedStream>
#include <PipeWireSourceStream>

#include "VideoStream.h"

namespace KRdp
{

struct Surface {
    uint16_t id = 0;
    uint32_t codecContextId = 0;
    QSize size;
    QPoint origin;
};

class VideoStreamSurface : public QObject
{
public:
    explicit VideoStreamSurface(VideoStream *stream, int monitorIndex = 0);
    ~VideoStreamSurface() override;

    void stopCapture();
    void setActiveEncodingMode(VideoStream::EncodingMode mode, quint8 quality, int requestedFrameRate);
    void setStreamingEnabled(bool enabled);
    void setVideoQuality(quint8 quality);
    void setRequestedSize(const QSize &size);
    void setPipeWireSource(quint32 nodeId, quint64 objectSerial, int fd);

    void queueFrame(const VideoFrame &frame);
    void onPacketReceived(const PipeWireEncodedStream::Packet &data);
    void onFrameReceived(const PipeWireFrame &data);

    std::unique_ptr<PipeWireEncodedStream> encodedStream;
    std::unique_ptr<PipeWireSourceStream> sourceStream;
    DmaBufHandler dmaBufHandler;
    int monitorIndex = 0;
    QPoint outputOrigin{0, 0};
    quint32 nodeId = 0;
    int pipeWireFd = -1;
    bool fdTransferredToEncodedStream = false;
    quint64 objectSerial = quint64(-1);
    Surface surface;
    QSize size;
    QSize requestedSize;
    QByteArray lastKeyFrameData;
    QSize lastKeyFrameSize;
    quint8 lastQuality = 100;
    bool awaitingH264KeyFrame = false;
    std::atomic<bool> pendingReset{true};

private:
    VideoStream *const m_stream;
};
}
