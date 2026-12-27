// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <QString>
#include <QVector>

#include <functional>

namespace chatterino {

struct HelixUnbanRequest {
    QString id;
    QString broadcasterId;
    QString broadcasterLogin;
    QString userId;
    QString userLogin;
    QString userName;
    QString text;
    QString status;
    QString createdAt;
};

/// Helix Get Unban Requests. The token is the logged-in Alpharino account.
/// Errors never include the token.
void fetchPendingUnbanRequests(
    const QString &broadcasterId, const QString &moderatorId,
    std::function<void(QVector<HelixUnbanRequest>)> onSuccess,
    std::function<void(QString)> onError);

/// Helix Resolve Unban Requests. `status` is "approved" or "denied".
void resolveUnbanRequest(const QString &broadcasterId,
                         const QString &moderatorId, const QString &requestId,
                         const QString &status, const QString &resolutionText,
                         std::function<void()> onSuccess,
                         std::function<void(QString)> onError);

}  // namespace chatterino
