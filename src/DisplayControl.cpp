// SPDX-FileCopyrightText: 2025 David Edmundson <davidedmundson@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "DisplayControl.h"
#include "PeerContext_p.h"
#include "RdpConnection.h"

#include <algorithm>

#include <QDebug>
#include <QSize>

#include <freerdp/peer.h>

#include "krdp_logging.h"

using namespace KRdp;

static UINT display_control_receive_monitor_layout(DispServerContext *context, const DISPLAY_CONTROL_MONITOR_LAYOUT_PDU *pdu)
{
    if (!context || !context->custom || !pdu || pdu->NumMonitors == 0 || !pdu->Monitors) {
        return CHANNEL_RC_OK;
    }

    QList<RdpMonitor> rawMonitors;
    rawMonitors.reserve(static_cast<qsizetype>(std::min<UINT32>(pdu->NumMonitors, 16u)));
    for (UINT32 i = 0; i < std::min<UINT32>(pdu->NumMonitors, 16u); ++i) {
        const auto &m = pdu->Monitors[i];
        RdpMonitor mon;
        mon.geometry = QRect(m.Left, m.Top, static_cast<int>(m.Width), static_cast<int>(m.Height));
        mon.isPrimary = (m.Flags & DISPLAY_CONTROL_MONITOR_PRIMARY) != 0;
        if (m.DesktopScaleFactor >= 100 && m.DesktopScaleFactor <= 500) {
            mon.scale = static_cast<qreal>(m.DesktopScaleFactor) / 100.0;
        }
        rawMonitors.push_back(mon);
    }

    const QList<RdpMonitor> normalized = VideoStream::normalizeMonitorLayout(rawMonitors);
    if (normalized.isEmpty()) {
        return CHANNEL_RC_OK;
    }

    QSize primarySize = normalized.first().geometry.size();
    for (const auto &mon : normalized) {
        if (mon.isPrimary) {
            primarySize = mon.geometry.size();
            break;
        }
    }

    auto c = static_cast<DisplayControl *>(context->custom);
    Q_EMIT c->requestedMonitorLayoutChanged(normalized);
    Q_EMIT c->requestedScreenSizeChanged(primarySize);

    return CHANNEL_RC_OK;
}

DisplayControl::DisplayControl(RdpConnection *session)
    : m_session(session)
{
}

bool DisplayControl::initialize()
{
    if (m_dispManager) {
        return true;
    }

    auto peerContext = reinterpret_cast<PeerContext *>(m_session->rdpPeer()->context);

    m_dispManager = disp_server_context_new(peerContext->virtualChannelManager);
    if (!m_dispManager) {
        qCWarning(KRDP) << "Failed creating DisplayControl context";
        return false;
    }

    m_dispManager->rdpcontext = m_session->rdpPeer()->context;
    m_dispManager->custom = this;

    m_dispManager->DispMonitorLayout = display_control_receive_monitor_layout;

    m_dispManager->MaxNumMonitors = 16;
    m_dispManager->MaxMonitorAreaFactorA = 8192;
    m_dispManager->MaxMonitorAreaFactorB = 8192;

    if (m_dispManager->Open(m_dispManager) != CHANNEL_RC_OK) {
        qCWarning(KRDP) << "Could not open DisplayControl context";
        return false;
    }
    if (m_dispManager->DisplayControlCaps(m_dispManager) != CHANNEL_RC_OK) {
        qCWarning(KRDP) << "Could not advertise DisplayControl capabilities";
        return false;
    }

    return true;
}

void DisplayControl::close()
{
    if (m_dispManager) {
        if (m_dispManager->Close) {
            (void)m_dispManager->Close(m_dispManager);
        }
        disp_server_context_free(m_dispManager);
        m_dispManager = nullptr;
    }
}
