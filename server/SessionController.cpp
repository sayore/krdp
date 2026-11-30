// SPDX-FileCopyrightText: 2024 Arjen Hiemstra <ahiemstra@heimr.nl>
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "SessionController.h"
#include "DisplayControl.h"
#include "VideoStream.h"

#include <QAction>
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusReply>
#include <QMenu>

#include <KLocalizedString>
#include <KUser>

#include <PipeWireSourceStream>

#include <Clipboard.h>
#include <Cursor.h>
#include <InputHandler.h>
#include <PortalSession.h>
#include <RdpConnection.h>
#include <Server.h>

#ifdef WITH_PLASMA_SESSION
#include <PlasmaScreencastV1Session.h>
#endif

#include "VideoStream.h"

using namespace Qt::StringLiterals;

class SessionWrapper : public QObject
{
    Q_OBJECT
public:
    SessionWrapper(KRdp::RdpConnection *conn, std::unique_ptr<KRdp::AbstractSession> &&sess, KStatusNotifierItem *sni)
        : session(std::move(sess))
        , connection(conn)
    {
        m_sni = sni;

        connect(session.get(), &KRdp::AbstractSession::error, this, &SessionWrapper::sessionError);
        connect(session.get(), &KRdp::AbstractSession::started, this, &SessionWrapper::onSessionStarted);
        connect(session.get(), &KRdp::AbstractSession::streamsChanged, this, &SessionWrapper::onStreamsChanged);
        connect(session.get(), &KRdp::AbstractSession::clipboardDataChanged, connection->clipboard(), &KRdp::Clipboard::setServerData);

        connect(connection->videoStream(), &KRdp::VideoStream::cursorChanged, this, &SessionWrapper::onCursorUpdate);
        connect(connection->videoStream(), &KRdp::VideoStream::sizeChanged, session.get(), &KRdp::AbstractSession::setSize);
        connect(connection->videoStream(), &KRdp::VideoStream::enabledChanged, this, &SessionWrapper::onVideoStreamEnabledChanged);
        connect(connection->videoStream(), &KRdp::VideoStream::requestedMonitorLayoutChanged, session.get(), &KRdp::AbstractSession::setRequestedMonitors);
        connect(connection->inputHandler(), &KRdp::InputHandler::inputEvent, session.get(), &KRdp::AbstractSession::sendEvent);
        connect(connection->clipboard(), &KRdp::Clipboard::clientDataChanged, session.get(), [clipboard = connection->clipboard(), this]() {
            session->setClipboardData(clipboard->getClipboard());
        });
        connect(connection->displayControl(),
                &KRdp::DisplayControl::requestedMonitorLayoutChanged,
                connection->videoStream(),
                &KRdp::VideoStream::setRequestedMonitorLayout);
        connect(connection->displayControl(),
                &KRdp::DisplayControl::requestedScreenSizeChanged,
                connection->videoStream(),
                [vs = connection->videoStream()](const QSize &sz) {
                    if (vs->requestedMonitorLayout().size() <= 1) {
                        vs->setRequestedSize(sz);
                    }
                });

        connect(connection, &QObject::destroyed, this, &SessionWrapper::onConnectionDestroyed);
    }

    void onCursorUpdate(const PipeWireCursor &cursor)
    {
        if (!connection) {
            return;
        }

        KRdp::Cursor::CursorUpdate update;
        update.hotspot = cursor.hotspot;
        update.image = cursor.texture;
        connection->cursor()->update(update);
    }

    void onVideoStreamEnabledChanged()
    {
        connection->videoStream()->setStreamingEnabled(m_sessionStarted && connection->videoStream()->enabled());
    }

    void applyStreams()
    {
        if (!connection) {
            return;
        }
        const auto streams = session->takePipeWireStreams();
        if (!streams.isEmpty()) {
            connection->videoStream()->setPipeWireSources(streams);
        } else {
            connection->videoStream()->setPipeWireSource(session->nodeId(), session->objectSerial(), session->takePipeWireFd());
        }
        connection->videoStream()->setStreamingEnabled(connection->videoStream()->enabled());
    }

    void onSessionStarted()
    {
        m_sessionStarted = true;
        applyStreams();
    }

    void onStreamsChanged()
    {
        if (m_sessionStarted) {
            applyStreams();
        }
    }

    void onConnectionDestroyed()
    {
        Q_EMIT connectionDestroyed(this);
    }

    Q_SIGNAL void sessionError();
    Q_SIGNAL void connectionDestroyed(SessionWrapper *wrapper);

    std::unique_ptr<KRdp::AbstractSession> session;
    QPointer<KRdp::RdpConnection> connection;
    KStatusNotifierItem *m_sni;
    bool m_sessionStarted = false;
};

SessionController::SessionController(KRdp::Server *server, SessionType sessionType)
    : m_server(server)
    , m_sessionType(sessionType)
{
    connect(m_server, &KRdp::Server::newConnectionCreated, this, &SessionController::onNewConnection);
    // Status notification item
    m_sni = new KStatusNotifierItem(u"krdpserver"_s, this);
    auto menu = new QMenu(u"quitMenu"_s);
    // Disable default quit button since it has confirmation dialog
    m_sni->setStandardActionsEnabled(false);
    m_sni->setTitle(i18n("RDP Server"));
    m_sni->setIconByName(u"preferences-system-network-remote"_s);
    m_sni->setStatus(KStatusNotifierItem::Passive);
    auto quitAction = new QAction(i18n("Quit"), menu);
    quitAction->setIcon(QIcon::fromTheme(QStringLiteral("application-exit")));
    connect(quitAction, &QAction::triggered, this, &SessionController::stopFromSNI);
    menu->addAction(quitAction);
    m_sni->setContextMenu(menu);
}

SessionController::~SessionController() noexcept
{
}

void SessionController::switchToGreeter()
{
    QDBusMessage message = QDBusMessage::createMethodCall(QStringLiteral("org.freedesktop.DisplayManager"),
                                                          QStringLiteral("/org/freedesktop/DisplayManager/Seat0"),
                                                          QStringLiteral("org.freedesktop.DisplayManager.Seat"),
                                                          QStringLiteral("SwitchToGreeter"));

    QDBusPendingCall pendingCall = QDBusConnection::systemBus().asyncCall(message);

    auto *watcher = new QDBusPendingCallWatcher(pendingCall);

    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, watcher, [watcher]() {
        QDBusPendingReply<> reply = *watcher;

        if (reply.isError()) {
            qWarning() << "Failed to switch to greeter:" << reply.error().name() << reply.error().message();
        } else {
            qDebug() << "Switched to greeter successfully.";
        }

        watcher->deleteLater();
    });
}

void SessionController::setMonitorIndex(const std::optional<int> &index)
{
    m_monitorIndex = index;
}

void SessionController::setVirtualMonitor(const KRdp::VirtualMonitor &virtualMonitor)
{
    m_virtualMonitor = virtualMonitor;
}

void SessionController::setQuality(const std::optional<int> &quality)
{
    m_quality = quality;
}

void SessionController::setAdaptiveQuality(bool adaptive)
{
    m_adaptiveQuality = adaptive;
}

SessionController::OperationMode SessionController::operationMode() const
{
    return m_operatingMode;
}

void SessionController::setOperationMode(OperationMode mode)
{
    m_operatingMode = mode;
}

void SessionController::setSessionLocked(bool locked)
{
    auto bus = QDBusConnection::systemBus();
    const QString service = u"org.freedesktop.login1"_s;

    QDBusMessage lockMsg = QDBusMessage::createMethodCall(service,
                                                          u"/org/freedesktop/login1/session/auto"_s,
                                                          u"org.freedesktop.login1.Session"_s,
                                                          locked ? u"Lock"_s : u"Unlock"_s);
    auto *lockWatcher = new QDBusPendingCallWatcher(bus.asyncCall(lockMsg), this);
    connect(lockWatcher, &QDBusPendingCallWatcher::finished, this, [locked](QDBusPendingCallWatcher *self) {
        const QDBusPendingReply<> reply = *self;
        if (reply.isError()) {
            qWarning() << "krdp: could not" << (locked ? "lock" : "unlock") << "the logind session:" << reply.error().message();
        }
        self->deleteLater();
    });
}

void SessionController::onNewConnection(KRdp::RdpConnection *newConnection)
{
    auto attached = std::make_shared<bool>(false);
    QPointer<KRdp::RdpConnection> safeConnection(newConnection);

    auto maybeAttachDesktopSession = [this, safeConnection, attached]() {
        if (*attached || !safeConnection) {
            return;
        }
        // Strict security boundary: NEVER create a PipeWire screencast, KWin EIS input
        // connection, or Clipboard bridge until guest authentication has succeeded
        // (either in onPostConnect() or via the isolated InBandGreeter).
        const auto st = safeConnection->state();
        if ((st != KRdp::RdpConnection::State::Activated && st != KRdp::RdpConnection::State::Streaming) || !safeConnection->isAuthenticated()) {
            return;
        }
        const QString authedUser = safeConnection->authenticatedUser();
        const QString sessionOwner = KUser().loginName();
        const bool requireSessionOwnerMatch =
            sessionOwner != u"plasmalogin"_s && (safeConnection->authenticatedViaPam() || (m_server->usePAMAuthentication() && m_server->users().isEmpty()));
        if (requireSessionOwnerMatch && (authedUser.isEmpty() || authedUser != sessionOwner)) {
            qWarning() << "Refusing to attach Plasma session owned by" << sessionOwner << "for mismatched authenticated user" << authedUser;
            safeConnection->close(KRdp::RdpConnection::CloseReason::None);
            return;
        }
        if (m_server->hyperVMode() && authedUser.isEmpty()) {
            qWarning() << "Refusing to attach Hyper-V desktop session without a bound authenticated user identity";
            safeConnection->close(KRdp::RdpConnection::CloseReason::None);
            return;
        }
        *attached = true;
        qInfo() << "Attaching desktop session for authenticated user" << (authedUser.isEmpty() ? QStringLiteral("<nla>") : authedUser);

        auto wrapper = std::make_unique<SessionWrapper>(safeConnection.data(), makeSession(), m_sni);
        if (m_virtualMonitor) {
            wrapper->session->setVirtualMonitor(*m_virtualMonitor);
        } else if (m_monitorIndex) {
            wrapper->session->setActiveStream(*m_monitorIndex);
        } else {
            // without an explicit override, we follow the operating mode
            KRdp::VirtualMonitor defaultMonitor;
            defaultMonitor.name = i18n("Remote Monitor");
            defaultMonitor.dpr = 1;
            defaultMonitor.size = QSize(1024, 768);
            switch (m_operatingMode) {
            case OperationMode::SharedAccess:
                // we do not set a virtual monitor, allowing the client to see all the existing session.
                break;
            case OperationMode::RemoteAccess:
                wrapper->session->setVirtualMonitor(defaultMonitor);
                // DAVE I kinda feel this shouldn't be here, we should message kwin which should then do this internally
                // we also want something to prevent a VT switch breaking things
                switchToGreeter();
                setSessionLocked(false);
                break;
            case OperationMode::AdditionalDisplay:
                wrapper->session->setVirtualMonitor(defaultMonitor);
                break;
            }
        }
        wrapper->session->setRequestedMonitors(safeConnection->videoStream()->requestedMonitorLayout());
        wrapper->connection->videoStream()->setAdaptiveQuality(m_adaptiveQuality);
        wrapper->connection->videoStream()->setVideoQuality(m_quality.value());
        connect(wrapper.get(), &SessionWrapper::connectionDestroyed, this, [this](SessionWrapper *wrapper) {
            m_wrappers.erase(std::remove_if(m_wrappers.begin(),
                                            m_wrappers.end(),
                                            [wrapper](std::unique_ptr<SessionWrapper> &entry) {
                                                return entry.get() == wrapper;
                                            }),
                             m_wrappers.end());

            if (m_wrappers.empty() && m_operatingMode == OperationMode::RemoteAccess) {
                setSessionLocked(true);
            }
        });

        connect(wrapper.get(), &SessionWrapper::sessionError, this, [safeConnection] {
            if (safeConnection) {
                safeConnection->close(KRdp::RdpConnection::CloseReason::None);
            }
        });

        wrapper->session->start();
        m_wrappers.push_back(std::move(wrapper));
    };

    connect(newConnection, &KRdp::RdpConnection::stateChanged, this, [maybeAttachDesktopSession](KRdp::RdpConnection::State state) {
        if (state == KRdp::RdpConnection::State::Activated || state == KRdp::RdpConnection::State::Streaming) {
            maybeAttachDesktopSession();
        }
    });
    connect(newConnection, &KRdp::RdpConnection::authenticatedChanged, this, [maybeAttachDesktopSession](bool authenticated) {
        if (authenticated) {
            maybeAttachDesktopSession();
        }
    });
}

void SessionController::stopFromSNI()
{
    // Uses dbus to stop the server service, like in the KCM
    // This kills all krdpserver instances, like a "panic button"
    QDBusInterface unit(u"org.freedesktop.systemd1"_s,
                        u"/org/freedesktop/systemd1/unit/app_2dorg_2ekde_2ekrdpserver_2eservice"_s,
                        u"org.freedesktop.systemd1.Unit"_s);

    unit.asyncCall(u"Stop"_s);
    QCoreApplication::quit();
}

std::unique_ptr<KRdp::AbstractSession> SessionController::makeSession()
{
#ifdef WITH_PLASMA_SESSION
    if (m_sessionType == SessionType::Plasma) {
        return std::make_unique<KRdp::PlasmaScreencastV1Session>();
    } else
#endif
    {
        return std::make_unique<KRdp::PortalSession>();
    }
}

#include "SessionController.moc"
