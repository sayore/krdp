// SPDX-FileCopyrightText: 2026 Amelie Krippner <amykrippner@outlook.de>
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include <QProcess>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#include <array>
#include <atomic>
#include <filesystem>
#include <sys/socket.h>
#include <unistd.h>

#include "RdpConnection.h"
#include "Server.h"
#include "VideoStream.h"

class VideoStreamQualityTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_tempDir;
    std::filesystem::path m_certPath;
    std::filesystem::path m_keyPath;

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_tempDir.isValid());
        m_certPath = std::filesystem::path(m_tempDir.filePath(QStringLiteral("server.crt")).toStdString());
        m_keyPath = std::filesystem::path(m_tempDir.filePath(QStringLiteral("server.key")).toStdString());

        QProcess openssl;
        openssl.start(QStringLiteral("openssl"),
                      {QStringLiteral("req"),
                       QStringLiteral("-x509"),
                       QStringLiteral("-newkey"),
                       QStringLiteral("rsa:2048"),
                       QStringLiteral("-nodes"),
                       QStringLiteral("-keyout"),
                       QString::fromStdString(m_keyPath.string()),
                       QStringLiteral("-out"),
                       QString::fromStdString(m_certPath.string()),
                       QStringLiteral("-days"),
                       QStringLiteral("1"),
                       QStringLiteral("-subj"),
                       QStringLiteral("/CN=krdp-video-quality-test")});
        QVERIFY(openssl.waitForFinished(15000));
        QCOMPARE(openssl.exitCode(), 0);
    }

    void testRepeatedResizeAndStaticQualityLifecycle()
    {
        KRdp::Server server;
        server.setTransport(KRdp::Server::Transport::Tcp);
        server.setAddress(QHostAddress::LocalHost);
        server.setPort(0);
        server.setUsePAMAuthentication(true);
        server.setTlsCertificate(m_certPath);
        server.setTlsCertificateKey(m_keyPath);
        QVERIFY(server.start());

        int fds[2] = {-1, -1};
        QCOMPARE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        KRdp::RdpConnection conn(&server, fds[0]);
        QTRY_COMPARE_WITH_TIMEOUT(conn.state(), KRdp::RdpConnection::State::Running, 2000);

        auto *vs = conn.videoStream();
        QVERIFY(vs != nullptr);

        // Configure VSOCK-style static high quality and exercise repeated resolution changes
        vs->setAdaptiveQuality(false);
        vs->setVideoQuality(95);
        vs->setRequestedSize(QSize(1920, 1080));
        vs->setRequestedSize(QSize(1280, 720));
        vs->setRequestedSize(QSize(2560, 1440));
        vs->setRequestedSize(QSize(1920, 1080));
        vs->setRequestedSize(QSize(1533, 871)); // odd drag dimensions aligned cleanly for YUV420
        vs->setRequestedSize(QSize()); // empty size ignored cleanly
        vs->reset();

        // Toggle adaptive quality on (TCP behavior) and exercise seeding + resize
        vs->setAdaptiveQuality(true);
        vs->seedQuality(70);
        vs->setRequestedSize(QSize(1600, 900));

        // 100 repeated resize cycles across alternating resolutions (stress test)
        const std::array<QSize, 6> resolutions = {
            QSize(1920, 1080),
            QSize(1280, 720),
            QSize(2560, 1440),
            QSize(1366, 768),
            QSize(3840, 2160),
            QSize(1024, 768),
        };
        vs->setAdaptiveQuality(false);
        vs->setVideoQuality(95);
        for (int cycle = 0; cycle < 100; ++cycle) {
            const QSize &sz = resolutions[static_cast<size_t>(cycle) % resolutions.size()];
            vs->setRequestedSize(sz);
            if ((cycle % 5) == 0) {
                vs->reset();
            }
            KRdp::VideoFrame frame;
            frame.size = sz;
            frame.isKeyFrame = (cycle % 2) == 0;
            vs->queueFrame(frame);
        }

        conn.close();
        ::close(fds[1]);
        QTRY_COMPARE_WITH_TIMEOUT(conn.state(), KRdp::RdpConnection::State::Closed, 2000);
        server.stop();
    }

    void testMultiMonitorNormalizationAndLifecycle()
    {
        // 1. Negative CS_MONITOR coordinates + odd dimensions + mixed heights
        const QList<KRdp::RdpMonitor> rawThreeScreen = {
            KRdp::RdpMonitor{.geometry = QRect(-1920, 0, 1920, 1080), .scale = 1.0, .isPrimary = false},
            KRdp::RdpMonitor{.geometry = QRect(0, 0, 2560, 1440), .scale = 1.25, .isPrimary = true},
            KRdp::RdpMonitor{.geometry = QRect(2560, -200, 1081, 1921), .scale = 1.0, .isPrimary = false},
        };
        const QList<KRdp::RdpMonitor> norm = KRdp::VideoStream::normalizeMonitorLayout(rawThreeScreen);
        QCOMPARE(norm.size(), 3);
        QCOMPARE(norm[0].geometry, QRect(0, 200, 1920, 1080));
        QVERIFY(!norm[0].isPrimary);
        QCOMPARE(norm[1].geometry, QRect(1920, 200, 2560, 1440));
        QVERIFY(norm[1].isPrimary);
        QCOMPARE(norm[2].geometry, QRect(4480, 0, 1080, 1920));
        QVERIFY(!norm[2].isPrimary);
        QCOMPARE(KRdp::VideoStream::monitorLayoutBoundingRect(norm), QRect(0, 0, 5560, 1920));

        // 2. Overlapping monitors repack non-overlappingly and enforce exactly one primary monitor
        const QList<KRdp::RdpMonitor> overlapping = {
            KRdp::RdpMonitor{.geometry = QRect(0, 0, 1920, 1080), .scale = 1.0, .isPrimary = true},
            KRdp::RdpMonitor{.geometry = QRect(500, 0, 1920, 1080), .scale = 1.0, .isPrimary = true},
        };
        const QList<KRdp::RdpMonitor> repacked = KRdp::VideoStream::normalizeMonitorLayout(overlapping);
        QCOMPARE(repacked.size(), 2);
        QVERIFY(!repacked[0].geometry.intersects(repacked[1].geometry));
        QVERIFY(repacked[0].isPrimary);
        QVERIFY(!repacked[1].isPrimary);

        // 3. >16 monitors capped at MS-RDPEGFX / RDPEDISP 16-monitor protocol limit
        QList<KRdp::RdpMonitor> twenty;
        for (int i = 0; i < 20; ++i) {
            twenty.push_back(KRdp::RdpMonitor{.geometry = QRect(i * 800, 0, 800, 600), .scale = 1.0, .isPrimary = (i == 0)});
        }
        const QList<KRdp::RdpMonitor> capped = KRdp::VideoStream::normalizeMonitorLayout(twenty);
        QCOMPARE(capped.size(), 16);

        // 4. Multi-surface VideoStream lifecycle (1 -> 3 -> 2 -> 1 monitors)
        KRdp::Server server;
        server.setTransport(KRdp::Server::Transport::Tcp);
        server.setAddress(QHostAddress::LocalHost);
        server.setPort(0);
        server.setUsePAMAuthentication(true);
        server.setTlsCertificate(m_certPath);
        server.setTlsCertificateKey(m_keyPath);
        QVERIFY(server.start());

        int fds[2] = {-1, -1};
        QCOMPARE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        KRdp::RdpConnection conn(&server, fds[0]);
        QTRY_COMPARE_WITH_TIMEOUT(conn.state(), KRdp::RdpConnection::State::Running, 2000);

        auto *vs = conn.videoStream();
        vs->setRequestedMonitorLayout(norm);
        QCOMPARE(vs->requestedMonitorLayout().size(), 3);

        const QList<KRdp::PipeWireStreamTarget> threeSources = {
            KRdp::PipeWireStreamTarget{.nodeId = 0, .fd = -1, .geometry = norm[0].geometry},
            KRdp::PipeWireStreamTarget{.nodeId = 0, .fd = -1, .geometry = norm[1].geometry},
            KRdp::PipeWireStreamTarget{.nodeId = 0, .fd = -1, .geometry = norm[2].geometry},
        };
        vs->setPipeWireSources(threeSources);

        for (int m = 0; m < 3; ++m) {
            KRdp::VideoFrame frame;
            frame.monitorIndex = m;
            frame.size = norm[m].geometry.size();
            frame.isKeyFrame = true;
            vs->queueFrame(frame);
        }

        // Shrink dynamically back to single monitor
        vs->setPipeWireSource(0, quint64(-1), -1);

        // Reconnect all three monitors and disconnect while their surfaces are live.
        const auto singleMonitorChildren = vs->children();
        vs->setPipeWireSources(threeSources);
        std::atomic<int> destroyedOnOwnerThread{0};
        QObject observer;
        int extraSurfaces = 0;
        for (auto *child : vs->children()) {
            if (!singleMonitorChildren.contains(child)) {
                ++extraSurfaces;
                connect(
                    child,
                    &QObject::destroyed,
                    &observer,
                    [&]() {
                        if (QThread::currentThread() == vs->thread()) {
                            ++destroyedOnOwnerThread;
                        }
                    },
                    Qt::DirectConnection);
            }
        }
        QCOMPARE(extraSurfaces, 2);
        conn.close();
        ::close(fds[1]);
        QTRY_COMPARE_WITH_TIMEOUT(conn.state(), KRdp::RdpConnection::State::Closed, 2000);
        QTRY_COMPARE(destroyedOnOwnerThread.load(), extraSurfaces);
        server.stop();
    }
};

QTEST_MAIN(VideoStreamQualityTest)
#include "videostreamqualitytest.moc"
