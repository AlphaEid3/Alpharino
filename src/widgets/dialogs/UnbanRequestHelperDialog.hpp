// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <QString>

class QWidget;

namespace chatterino {

struct UnbanRequestLinkTarget {
    QString channelId;
    QString channelLogin;
    QString requestId;
};

/// Link value is channel id, channel login, and request id, one per line.
UnbanRequestLinkTarget parseUnbanRequestLink(const QString &value);

/// Set ALPHARINO_MOCK_UNBAN=1 to open sample data. That path never calls
/// Helix, so Approve and Deny cannot resolve a real request.
/// ALPHARINO_MOCK_UNBAN_OPEN=1 also opens the sample window at startup.
bool unbanRequestPreviewEnabled();

void showUnbanRequestHelper(const QString &channelId,
                            const QString &channelLogin, QWidget *parent,
                            const QString &focusRequestId = {});

/// Local system line: "Unban request from <user>", with the name as a link.
void addUnbanRequestNotice(const QString &broadcasterId,
                           const QString &userLogin, const QString &userName,
                           const QString &requestId);

}  // namespace chatterino
