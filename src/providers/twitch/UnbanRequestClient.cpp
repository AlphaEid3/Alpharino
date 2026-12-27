// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/twitch/UnbanRequestClient.hpp"

#include "Application.hpp"
#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "providers/twitch/TwitchAccount.hpp"
#include "util/PostToThread.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUrl>
#include <QUrlQuery>

#include <optional>

namespace chatterino {
namespace {

constexpr int kTimeoutMs = 15000;

struct HelixAuth {
    QString clientId;
    QString token;
    QString userId;
};

std::optional<HelixAuth> currentHelixAuth()
{
    if (!getApp())
    {
        return std::nullopt;
    }
    const auto account = getApp()->getAccounts()->twitch.getCurrent();
    if (!account || account->isAnon())
    {
        return std::nullopt;
    }
    HelixAuth auth;
    auth.clientId = account->getOAuthClient();
    auth.token = account->getOAuthToken();
    auth.userId = account->getUserId();
    if (auth.clientId.isEmpty() || auth.token.isEmpty() ||
        auth.userId.isEmpty())
    {
        return std::nullopt;
    }
    return auth;
}

QString statusText(const NetworkResult &result)
{
    const auto code = result.status().value_or(0);
    if (code == 401 || code == 403)
    {
        return QStringLiteral("Re-login to Alpharino to use unban requests.");
    }
    if (code == 0)
    {
        return QStringLiteral("Couldn't reach Twitch.");
    }
    return QStringLiteral("Twitch returned HTTP %1.").arg(code);
}

HelixUnbanRequest requestFromJson(const QJsonObject &object)
{
    HelixUnbanRequest request;
    request.id = object.value(QStringLiteral("id")).toString();
    request.broadcasterId =
        object.value(QStringLiteral("broadcaster_id")).toString();
    request.broadcasterLogin =
        object.value(QStringLiteral("broadcaster_login")).toString();
    request.userId = object.value(QStringLiteral("user_id")).toString();
    request.userLogin = object.value(QStringLiteral("user_login")).toString();
    request.userName = object.value(QStringLiteral("user_name")).toString();
    request.text = object.value(QStringLiteral("text")).toString();
    request.status = object.value(QStringLiteral("status")).toString();
    request.createdAt = object.value(QStringLiteral("created_at")).toString();
    if (request.userName.isEmpty())
    {
        request.userName = request.userLogin;
    }
    return request;
}

}  // namespace

void fetchPendingUnbanRequests(
    const QString &broadcasterId, const QString &moderatorId,
    std::function<void(QVector<HelixUnbanRequest>)> onSuccess,
    std::function<void(QString)> onError)
{
    const auto auth = currentHelixAuth();
    if (!auth)
    {
        if (onError)
        {
            onError(
                QStringLiteral("Re-login to Alpharino to use unban requests."));
        }
        return;
    }
    const auto moderator = moderatorId.isEmpty() ? auth->userId : moderatorId;

    QUrl url(QStringLiteral(
        "https://api.twitch.tv/helix/moderation/unban_requests"));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("broadcaster_id"), broadcasterId);
    query.addQueryItem(QStringLiteral("moderator_id"), moderator);
    query.addQueryItem(QStringLiteral("status"), QStringLiteral("pending"));
    query.addQueryItem(QStringLiteral("first"), QStringLiteral("20"));
    url.setQuery(query);

    auto request =
        NetworkRequest(url)
            .header("Client-ID", auth->clientId)
            .header("Authorization", QStringLiteral("Bearer ") + auth->token)
            .timeout(kTimeoutMs)
            .concurrent()
            .onSuccess([onSuccess](const NetworkResult &result) {
                const auto array = QJsonDocument::fromJson(result.getData())
                                       .object()
                                       .value(QStringLiteral("data"))
                                       .toArray();
                QVector<HelixUnbanRequest> requests;
                requests.reserve(array.size());
                for (const auto &value : array)
                {
                    auto request = requestFromJson(value.toObject());
                    if (!request.id.isEmpty())
                    {
                        requests.push_back(std::move(request));
                    }
                }
                runInGuiThread([onSuccess, requests = std::move(requests)]() {
                    if (onSuccess)
                    {
                        onSuccess(requests);
                    }
                });
            })
            .onError([onError](const NetworkResult &result) {
                const auto message = statusText(result);
                runInGuiThread([onError, message] {
                    if (onError)
                    {
                        onError(message);
                    }
                });
            });
    request.execute();
}

void resolveUnbanRequest(const QString &broadcasterId,
                         const QString &moderatorId, const QString &requestId,
                         const QString &status, const QString &resolutionText,
                         std::function<void()> onSuccess,
                         std::function<void(QString)> onError)
{
    const auto auth = currentHelixAuth();
    if (!auth)
    {
        if (onError)
        {
            onError(
                QStringLiteral("Re-login to Alpharino to use unban requests."));
        }
        return;
    }
    const auto moderator = moderatorId.isEmpty() ? auth->userId : moderatorId;

    QUrl url(QStringLiteral(
        "https://api.twitch.tv/helix/moderation/unban_requests"));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("broadcaster_id"), broadcasterId);
    query.addQueryItem(QStringLiteral("moderator_id"), moderator);
    query.addQueryItem(QStringLiteral("unban_request_id"), requestId);
    url.setQuery(query);

    QJsonObject body;
    body.insert(QStringLiteral("status"), status);
    const auto note = resolutionText.trimmed();
    if (!note.isEmpty())
    {
        body.insert(QStringLiteral("resolution_text"), note);
    }

    NetworkRequest(url, NetworkRequestType::Patch)
        .header("Client-ID", auth->clientId)
        .header("Authorization", QStringLiteral("Bearer ") + auth->token)
        .timeout(kTimeoutMs)
        .json(body)
        .concurrent()
        .onSuccess([onSuccess](const NetworkResult &) {
            runInGuiThread([onSuccess] {
                if (onSuccess)
                {
                    onSuccess();
                }
            });
        })
        .onError([onError](const NetworkResult &result) {
            const auto message = statusText(result);
            runInGuiThread([onError, message] {
                if (onError)
                {
                    onError(message);
                }
            });
        })
        .execute();
}

}  // namespace chatterino
