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

    // Prefer the primary monitor if the client advertises multiple monitors rather than
    // tearing down the channel with CHANNEL_RC_BAD_CHANNEL.
    const DISPLAY_CONTROL_MONITOR_LAYOUT *chosen = &pdu->Monitors[0];
    for (UINT32 i = 0; i < pdu->NumMonitors; ++i) {
        if (pdu->Monitors[i].Flags & DISPLAY_CONTROL_MONITOR_PRIMARY) {
            chosen = &pdu->Monitors[i];
            break;
        }
    }

    // Clamp to MS-RDPEGFX / RDPEDISP bounds and align to even dimensions required by YUV420 H.264.
    const int width = static_cast<int>(std::clamp<UINT32>(chosen->Width, 200u, 8192u) & ~1u);
    const int height = static_cast<int>(std::clamp<UINT32>(chosen->Height, 200u, 8192u) & ~1u);
    const QSize monitorSize(width, height);

    auto c = static_cast<DisplayControl *>(context->custom);
    Q_EMIT c->requestedScreenSizeChanged(monitorSize);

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

    m_dispManager->MaxNumMonitors = 1;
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
