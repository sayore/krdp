// SPDX-FileCopyrightText: 2023 Arjen Hiemstra <ahiemstra@heimr.nl>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "PortalSession.h"

#include <QGuiApplication>
#include <QProcess>
#include <QQueue>
#include <QScreen>
#include <QTimer>
#include <unistd.h>

#include <KConfigGroup>
#include <KSharedConfig>

#include "EiConnection.h"
#include "PortalSession_p.h"
#include "krdp_logging.h"
#ifdef WITH_PLASMA_SESSION
#include "screencasting_p.h"
#endif
#include "xdp_dbus_remotedesktop_interface.h"
#include "xdp_dbus_screencast_interface.h"

using namespace Qt::StringLiterals;

namespace KRdp
{

static const QString dbusService = QStringLiteral("org.freedesktop.portal.Desktop");
static const QString dbusPath = QStringLiteral("/org/freedesktop/portal/desktop");
static const QString dbusRequestInterface = QStringLiteral("org.freedesktop.portal.Request");
static const QString dbusResponse = QStringLiteral("Response");
static const QString dbusSessionInterface = QStringLiteral("org.freedesktop.portal.Session");

const QDBusArgument &operator>>(const QDBusArgument &arg, PortalSessionStream &stream)
{
    arg.beginStructure();
    arg >> stream.nodeId;

    arg.beginMap();
    while (!arg.atEnd()) {
        QString key;
        QVariant map;
        arg.beginMapEntry();
        arg >> key >> map;
        arg.endMapEntry();
        stream.map.insert(key, map);
    }
    arg.endMap();
    arg.endStructure();

    return arg;
}

QString PortalRequest::requestPath(const QString &handleToken)
{
    // The portal derives the request path from the caller's unique name, e.g. ":1.42" -> "1_42"
    QString sender = QDBusConnection::sessionBus().baseService().mid(1);
    sender.replace(u'.', u'_');
    return QStringLiteral("/org/freedesktop/portal/desktop/request/%1/%2").arg(sender, handleToken);
}

void PortalRequest::listen(const QString &path)
{
    if (!m_path.isEmpty()) {
        QDBusConnection::sessionBus().disconnect(QString{}, m_path, dbusRequestInterface, dbusResponse, this, SLOT(onFinished(uint, QVariantMap)));
    }
    m_path = path;
    QDBusConnection::sessionBus().connect(QString{}, m_path, dbusRequestInterface, dbusResponse, this, SLOT(onFinished(uint, QVariantMap)));
}

void PortalRequest::start(const QDBusPendingCall &call)
{
    QDBusPendingReply<QDBusObjectPath> reply = call;
    reply.waitForFinished();
    if (reply.isError()) {
        m_callback(-1, {{QStringLiteral("errorMessage"), reply.error().message()}});
        deleteLater();
        return;
    }

    // Portals older than 0.9 don't derive the request path from the handle token
    if (reply.value().path() != m_path) {
        listen(reply.value().path());
    }
}

void PortalRequest::onFinished(uint code, const QVariantMap &result)
{
    if (m_context) {
        m_callback(code, result);
    }
    deleteLater();
}

class KRDP_NO_EXPORT PortalSession::Private
{
public:
    explicit Private(PortalSession *qq)
        : q(qq)
    {
        startupPublishTimer.setSingleShot(true);
        startupPublishTimer.setInterval(300);
        QObject::connect(&startupPublishTimer, &QTimer::timeout, q, [this]() {
            publishCurrentStreams();
            applyKScreenLayout();
        });

        kscreenLayoutTimer.setSingleShot(true);
        kscreenLayoutTimer.setInterval(150);
        QObject::connect(&kscreenLayoutTimer, &QTimer::timeout, q, [this]() {
            runKScreenDoctorNow();
        });
    }

    ~Private()
    {
        startupPublishTimer.stop();
        kscreenLayoutTimer.stop();
#ifdef WITH_PLASMA_SESSION
        extraMonitors.clear();
        extraScreencasting.reset();
#endif
        if (basePipeWireFd >= 0) {
            ::close(basePipeWireFd);
            basePipeWireFd = -1;
        }
    }

    PortalSession *q = nullptr;
    Server *server = nullptr;

    std::unique_ptr<OrgFreedesktopPortalRemoteDesktopInterface> remoteInterface;
    std::unique_ptr<OrgFreedesktopPortalScreenCastInterface> screencastInterface;

    QDBusObjectPath sessionPath;
    QString mappingId;

    int basePipeWireFd = -1;
    QList<PortalSessionStream> portalStreams;

#ifdef WITH_PLASMA_SESSION
    struct ExtraVirtualMonitor {
        QString name;
        QRect targetGeometry;
        qreal scale = 1.0;
        std::unique_ptr<ScreencastingStream> stream;
        quint32 nodeId = 0;
        quint64 objectSerial = quint64(-1);
    };
    std::unique_ptr<Screencasting> extraScreencasting;
    std::vector<ExtraVirtualMonitor> extraMonitors;
#endif

    std::unique_ptr<EiConnection> eiConnection;
    QTimer startupPublishTimer;
    QTimer kscreenLayoutTimer;

    void syncMonitorsAndPublish();
    void publishCurrentStreams();
    void applyKScreenLayout();
    void runKScreenDoctorNow();
};

QString createHandleToken()
{
    return QStringLiteral("krdp%1").arg(QRandomGenerator::global()->generate());
}

PortalSession::PortalSession()
    : AbstractSession()
    , d(std::make_unique<Private>(this))
{
    d->remoteInterface = std::make_unique<OrgFreedesktopPortalRemoteDesktopInterface>(dbusService, dbusPath, QDBusConnection::sessionBus());
    d->screencastInterface = std::make_unique<OrgFreedesktopPortalScreenCastInterface>(dbusService, dbusPath, QDBusConnection::sessionBus());

    if (!d->remoteInterface->isValid() || !d->screencastInterface->isValid()) {
        qCWarning(KRDP) << "Could not connect to Freedesktop Remote Desktop Portal";
        return;
    }
}

PortalSession::~PortalSession()
{
    d->startupPublishTimer.stop();
    d->kscreenLayoutTimer.stop();
#ifdef WITH_PLASMA_SESSION
    d->extraMonitors.clear();
    d->extraScreencasting.reset();
#endif

    if (d->sessionPath.path().isEmpty()) {
        qCDebug(KRDP) << "No portal session to close (session was never created)";
        return;
    }

    auto closeMessage = QDBusMessage::createMethodCall(dbusService, d->sessionPath.path(), dbusSessionInterface, QStringLiteral("Close"));
    QDBusConnection::sessionBus().asyncCall(closeMessage);

    qCDebug(KRDP) << "Closing Freedesktop Portal Session";
}

void PortalSession::start()
{
    qCDebug(KRDP) << "Initializing Freedesktop Portal Session";

    const QString handleToken = createHandleToken();
    auto parameters = QVariantMap{
        {QStringLiteral("handle_token"), handleToken},
        {QStringLiteral("session_handle_token"), createHandleToken()},
    };
    auto request = new PortalRequest(handleToken, this, &PortalSession::onCreateSession);
    request->start(d->remoteInterface->CreateSession(parameters));
}

void PortalSession::sendEvent(const std::shared_ptr<QEvent> &event)
{
    if (isStarted() && d->eiConnection) {
        QSize targetSize = size();
        QString targetMapping = d->mappingId;
        const auto mappedEvent = mapPointerEventToStream(event, targetSize, targetMapping);
        d->eiConnection->sendEvent(mappedEvent, targetSize, targetMapping);
    }
}

void PortalSession::onRequestedMonitorsChanged()
{
    if (d->basePipeWireFd >= 0 && !d->portalStreams.isEmpty()) {
        d->syncMonitorsAndPublish();
    }
}

void PortalSession::onCreateSession(uint code, const QVariantMap &result)
{
    if (code != 0) {
        qCWarning(KRDP) << "Could not open a new remote desktop session, error code" << code;
        Q_EMIT error();
        return;
    }

    d->sessionPath = QDBusObjectPath(result.value(QStringLiteral("session_handle")).toString());

    static const uint PermissionsPersistUntilExplicitlyRevoked = 2;

    const QString handleToken = createHandleToken();
    auto parameters = QVariantMap{
        {QStringLiteral("types"), 7u},
        {QStringLiteral("handle_token"), handleToken},
        {QStringLiteral("persist_mode"), PermissionsPersistUntilExplicitlyRevoked},
    };
    // name is set explicitly as this is also used by the KCM
    KConfigGroup restorationGroup = KSharedConfig::openStateConfig(QStringLiteral("krdp-serverstaterc"))->group(QStringLiteral("General"));
    QString restoreToken = restorationGroup.readEntry(QStringLiteral("restorationToken"));

    // this is a compatibility path for krdp < 6.3 that used a different name and in .config
    // in 6.4 onwards it can be killed
    if (restoreToken.isEmpty()) {
        KConfigGroup restorationGroup = KSharedConfig::openConfig(QStringLiteral("krdp-serverrc"))->group(QStringLiteral("General"));
        restoreToken = restorationGroup.readEntry(QStringLiteral("restorationToken"));
    } // end compat

    if (!restoreToken.isEmpty()) {
        parameters[QStringLiteral("restore_token")] = restoreToken;
    }

    auto request = new PortalRequest(handleToken, this, &PortalSession::onDevicesSelected);
    request->start(d->remoteInterface->SelectDevices(d->sessionPath, parameters));
}

void PortalSession::onDevicesSelected(uint code, const QVariantMap & /*result*/)
{
    if (code != 0) {
        qCWarning(KRDP) << "Could not select devices for remote desktop session, error code" << code;
        Q_EMIT error();
        return;
    }

    QVariantMap parameters;
    if (virtualMonitor()) {
        parameters = {{QStringLiteral("types"), 4u}}; // VIRTUAL
    } else {
        // Request all available monitors in SharedAccess mode (!activeStream().has_value()),
        // or multiple so a specific activeStream() index can be chosen.
        parameters = {{QStringLiteral("types"), 1u}, // MONITOR
                      {QStringLiteral("multiple"), true}};
    }
    parameters[QStringLiteral("cursor_mode")] = 4u; // Metadata

    const QString handleToken = createHandleToken();
    parameters[QStringLiteral("handle_token")] = handleToken;
    auto request = new PortalRequest(handleToken, this, &PortalSession::onSourcesSelected);
    request->start(d->screencastInterface->SelectSources(d->sessionPath, parameters));
}

void PortalSession::onSourcesSelected(uint code, const QVariantMap & /*result*/)
{
    if (code != 0) {
        qCWarning(KRDP) << "Could not select sources for screencast session, error code" << code;
        Q_EMIT error();
        return;
    }

    const QString handleToken = createHandleToken();
    auto parameters = QVariantMap{
        {QStringLiteral("handle_token"), handleToken},
    };
    auto request = new PortalRequest(handleToken, this, &PortalSession::onSessionStarted);
    request->start(d->remoteInterface->Start(d->sessionPath, QString{}, parameters));
}

void KRdp::PortalSession::onSessionStarted(uint code, const QVariantMap &result)
{
    if (code != 0) {
        qCWarning(KRDP) << "Could not start screencast session, error code" << code;
        Q_EMIT error();
        return;
    }

    if (result.value(QStringLiteral("devices")).toUInt() == 0) {
        qCWarning(KRDP) << "No devices were granted" << result;
        Q_EMIT error();
        return;
    }

    KConfigGroup restorationGroup = KSharedConfig::openStateConfig(QStringLiteral("krdp-serverstaterc"))->group(QStringLiteral("General"));
    restorationGroup.writeEntry("restorationToken", result.value(QStringLiteral("restore_token")));

    const auto streams = qdbus_cast<QList<PortalSessionStream>>(result.value(QStringLiteral("streams")));
    if (streams.isEmpty()) {
        qCWarning(KRDP) << "No screencast streams supplied";
        Q_EMIT error();
        return;
    }

    auto watcher = new QDBusPendingCallWatcher(d->screencastInterface->OpenPipeWireRemote(d->sessionPath, QVariantMap{}));
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, streams](QDBusPendingCallWatcher *watcher) {
        auto reply = QDBusReply<QDBusUnixFileDescriptor>(*watcher);
        if (reply.isValid()) {
            if (d->basePipeWireFd >= 0) {
                ::close(d->basePipeWireFd);
            }
            d->basePipeWireFd = reply.value().takeFileDescriptor();
            d->portalStreams = streams;

            QDBusConnection::sessionBus().connect(u"org.freedesktop.portal.Desktop"_s,
                                                  d->sessionPath.path(),
                                                  u"org.freedesktop.portal.Session"_s,
                                                  u"Closed"_s,
                                                  this,
                                                  SLOT(onSessionClosed()));
            qCDebug(KRDP) << "Started Freedesktop Portal session with" << streams.size() << "portal stream(s)";
            d->syncMonitorsAndPublish();
        } else {
            qCWarning(KRDP) << "Could not open pipewire remote";
            Q_EMIT error();
        }
        watcher->deleteLater();
    });

    connectToEis();
}

void PortalSession::Private::syncMonitorsAndPublish()
{
    if (portalStreams.isEmpty() || basePipeWireFd < 0) {
        return;
    }

    // Explicit single-monitor or virtual-monitor mode
    if (q->virtualMonitor().has_value() || q->activeStream().has_value()) {
#ifdef WITH_PLASMA_SESSION
        extraMonitors.clear();
#endif
        int streamIndex = q->activeStream().value_or(0);
        if (streamIndex < 0 || streamIndex >= portalStreams.size()) {
            qCWarning(KRDP) << "Requested monitor index out of range, using first monitor";
            q->setActiveStream(0);
            streamIndex = 0;
        }
        const auto &stream = portalStreams.at(streamIndex);
        const QSize sz = qdbus_cast<QSize>(stream.map.value(u"size"_s));
        q->setLogicalSize(sz);
        mappingId = stream.map.value(u"mapping_id"_s).toString();
        q->setNodeId(stream.nodeId);
        const int dupSingle = ::dup(basePipeWireFd);
        if (dupSingle >= 0) {
            q->setPipeWireFd(dupSingle);
        }
        PipeWireStreamTarget target;
        target.nodeId = stream.nodeId;
        target.fd = ::dup(basePipeWireFd);
        target.geometry = QRect(QPoint(0, 0), sz);
        target.mappingId = mappingId;
        q->setPipeWireStreams({target});
        if (!q->isStarted()) {
            q->setStarted(true);
        }
        return;
    }

    const QList<RdpMonitor> wanted = q->requestedMonitors();
    const qsizetype hostCount = portalStreams.size();

#ifdef WITH_PLASMA_SESSION
    const qsizetype extraNeeded = std::max<qsizetype>(0, wanted.size() - hostCount);
    if (extraNeeded == 0) {
        extraMonitors.clear();
    } else {
        if (!extraScreencasting) {
            extraScreencasting = std::make_unique<Screencasting>(q);
        }
        if (extraScreencasting->isAvailable()) {
            if (extraMonitors.size() > static_cast<size_t>(extraNeeded)) {
                extraMonitors.resize(static_cast<size_t>(extraNeeded));
            }
            for (qsizetype k = 0; k < extraNeeded; ++k) {
                const RdpMonitor &monSpec = wanted[hostCount + k];
                const QString outName = u"KRDP-Monitor-%1"_s.arg(hostCount + k + 1);
                const bool needsRecreate = static_cast<size_t>(k) >= extraMonitors.size() || !extraMonitors[static_cast<size_t>(k)].stream
                    || extraMonitors[static_cast<size_t>(k)].targetGeometry.size() != monSpec.geometry.size();
                if (static_cast<size_t>(k) >= extraMonitors.size()) {
                    extraMonitors.push_back(ExtraVirtualMonitor{});
                }
                auto &slot = extraMonitors[static_cast<size_t>(k)];
                slot.name = outName;
                slot.targetGeometry = monSpec.geometry;
                slot.scale = monSpec.scale;
                if (needsRecreate) {
                    slot.nodeId = 0;
                    slot.objectSerial = quint64(-1);
                    slot.stream.reset(extraScreencasting->createVirtualMonitorStream(outName, monSpec.geometry.size(), monSpec.scale, Screencasting::Metadata));
                    if (slot.stream) {
                        qCInfo(KRDP) << "Created dynamic KWin virtual monitor" << outName << "geometry=" << monSpec.geometry << "scale=" << monSpec.scale;
                        QObject::connect(slot.stream.get(), &ScreencastingStream::serial, q, [this, k](quint64 ser) {
                            if (static_cast<size_t>(k) < extraMonitors.size()) {
                                extraMonitors[static_cast<size_t>(k)].objectSerial = ser;
                            }
                        });
                        QObject::connect(slot.stream.get(), &ScreencastingStream::created, q, [this, k](quint32 nid) {
                            if (static_cast<size_t>(k) < extraMonitors.size()) {
                                extraMonitors[static_cast<size_t>(k)].nodeId = nid;
                                bool allReady = true;
                                for (const auto &em : extraMonitors) {
                                    if (em.nodeId == 0) {
                                        allReady = false;
                                        break;
                                    }
                                }
                                if (allReady) {
                                    startupPublishTimer.stop();
                                    publishCurrentStreams();
                                    applyKScreenLayout();
                                }
                            }
                        });
                    }
                }
            }
        } else {
            qCInfo(KRDP) << "Client requested" << wanted.size() << "monitors on a" << hostCount
                         << "-monitor host, but zkde_screencast_unstable_v1 is unavailable for creating virtual screens";
        }
    }

    // If we just created extra virtual monitors that haven't emitted created(nodeId) yet,
    // wait briefly (typically ~10 ms; 300 ms fallback cap) so all screens start together cleanly.
    bool waitingForExtra = false;
    for (const auto &em : extraMonitors) {
        if (em.stream && em.nodeId == 0) {
            waitingForExtra = true;
            break;
        }
    }
    if (waitingForExtra) {
        startupPublishTimer.start();
        return;
    }
#endif

    publishCurrentStreams();
    if (wanted.size() > 1) {
        applyKScreenLayout();
    }
}

void PortalSession::Private::publishCurrentStreams()
{
    if (portalStreams.isEmpty() || basePipeWireFd < 0) {
        return;
    }

    const QList<RdpMonitor> wanted = q->requestedMonitors();
    QList<RdpMonitor> hostLayout;
    hostLayout.reserve(portalStreams.size());
    for (qsizetype i = 0; i < portalStreams.size(); ++i) {
        const auto &ps = portalStreams[i];
        const QPoint pos = ps.map.contains(u"position"_s) ? qdbus_cast<QPoint>(ps.map.value(u"position"_s)) : QPoint(int(i) * 1920, 0);
        QSize sz = qdbus_cast<QSize>(ps.map.value(u"size"_s));
        if (i < wanted.size() && !wanted[i].geometry.isEmpty()) {
            sz = wanted[i].geometry.size();
        }
        if (sz.isEmpty()) {
            sz = QSize(1920, 1080);
        }
        RdpMonitor rm;
        rm.geometry = (i < wanted.size()) ? wanted[i].geometry : QRect(pos, sz);
        rm.isPrimary = (i < wanted.size()) ? wanted[i].isPrimary : (i == 0);
        hostLayout.push_back(rm);
    }

#ifdef WITH_PLASMA_SESSION
    for (const auto &extra : extraMonitors) {
        if (extra.nodeId != 0) {
            RdpMonitor rm;
            rm.geometry = extra.targetGeometry;
            rm.scale = extra.scale;
            rm.isPrimary = false;
            hostLayout.push_back(rm);
        }
    }
#endif

    const QList<RdpMonitor> normalized = VideoStream::normalizeMonitorLayout(hostLayout);
    QList<PipeWireStreamTarget> targets;
    targets.reserve(normalized.size());

    for (qsizetype i = 0; i < portalStreams.size() && i < normalized.size(); ++i) {
        const auto &ps = portalStreams[i];
        PipeWireStreamTarget t;
        t.nodeId = ps.nodeId;
        t.fd = ::dup(basePipeWireFd);
        t.geometry = normalized[i].geometry;
        t.mappingId = ps.map.value(u"mapping_id"_s).toString();
        targets.push_back(t);
    }

#ifdef WITH_PLASMA_SESSION
    qsizetype normIdx = portalStreams.size();
    for (const auto &extra : extraMonitors) {
        if (extra.nodeId == 0 || normIdx >= normalized.size()) {
            continue;
        }
        PipeWireStreamTarget t;
        t.nodeId = extra.nodeId;
        t.objectSerial = extra.objectSerial;
        t.fd = -1;
        t.geometry = normalized[normIdx].geometry;
        targets.push_back(t);
        ++normIdx;
    }
#endif

    if (targets.isEmpty()) {
        return;
    }

    mappingId = targets[0].mappingId;
    const QRect totalBounds = VideoStream::monitorLayoutBoundingRect(normalized);
    q->setLogicalSize(totalBounds.size());
    q->setNodeId(targets[0].nodeId);
    if (!q->isStarted()) {
        const int dupPrimary = ::dup(basePipeWireFd);
        if (dupPrimary >= 0) {
            q->setPipeWireFd(dupPrimary);
        }
        q->setPipeWireStreams(targets);
        q->setStarted(true);
    } else {
        q->setPipeWireStreams(targets);
    }
}

void PortalSession::Private::applyKScreenLayout()
{
    const QList<RdpMonitor> wanted = q->requestedMonitors();
    if (wanted.size() <= 1 || !qGuiApp) {
        return;
    }
    kscreenLayoutTimer.start();
}

void PortalSession::Private::runKScreenDoctorNow()
{
    const QList<RdpMonitor> currentWanted = q->requestedMonitors();
    const auto screens = qGuiApp ? qGuiApp->screens() : QList<QScreen *>{};
    if (currentWanted.size() <= 1 || screens.size() <= 1) {
        return;
    }

    // Separate native/DRM host outputs (e.g. Virtual-1) from dynamically created KRDP-Monitor-* outputs
    // so each screen is placed at its exact intended monitor coordinate.
    QList<QScreen *> hostScreens;
    for (QScreen *scr : screens) {
        if (scr && !scr->name().contains(u"KRDP-Monitor-"_s, Qt::CaseInsensitive)) {
            hostScreens.push_back(scr);
        }
    }

    QStringList args;
    for (qsizetype i = 0; i < std::min<qsizetype>(hostScreens.size(), currentWanted.size()); ++i) {
        const QRect &g = currentWanted[i].geometry;
        args << u"output.%1.position.%2,%3"_s.arg(hostScreens[i]->name()).arg(g.x()).arg(g.y());
    }

#ifdef WITH_PLASMA_SESSION
    for (size_t k = 0; k < extraMonitors.size(); ++k) {
        const qsizetype wantedIdx = static_cast<qsizetype>(portalStreams.size()) + static_cast<qsizetype>(k);
        if (wantedIdx >= currentWanted.size()) {
            break;
        }
        for (QScreen *scr : screens) {
            if (scr && scr->name().contains(extraMonitors[k].name, Qt::CaseInsensitive)) {
                const QRect &g = currentWanted[wantedIdx].geometry;
                args << u"output.%1.position.%2,%3"_s.arg(scr->name()).arg(g.x()).arg(g.y());
                break;
            }
        }
    }
#endif

    if (!args.isEmpty()) {
        auto *proc = new QProcess(q);
        QObject::connect(proc, &QProcess::finished, proc, &QObject::deleteLater);
        proc->start(u"kscreen-doctor"_s, args);
    }
}

void PortalSession::onSessionClosed()
{
    qCWarning(KRDP) << "Portal session was closed!";
    Q_EMIT error();
}

void PortalSession::connectToEis()
{
    auto watcher = new QDBusPendingCallWatcher(d->remoteInterface->ConnectToEIS(d->sessionPath, QVariantMap{}), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *watcher) {
        watcher->deleteLater();

        const QDBusPendingReply<QDBusUnixFileDescriptor> reply = *watcher;
        if (reply.isError()) {
            qCWarning(KRDP) << "Could not connect portal session to EIS:" << reply.error().message();
            Q_EMIT error();
            return;
        }

        d->eiConnection = std::make_unique<EiConnection>(reply.value().takeFileDescriptor(), this);
        if (!d->eiConnection->isValid()) {
            Q_EMIT error();
            return;
        }
        connect(d->eiConnection.get(), &EiConnection::error, this, &PortalSession::error);
    });
}
}

#include "moc_PortalSession_p.cpp"

#include "moc_PortalSession.cpp"
