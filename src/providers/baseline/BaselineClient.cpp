// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/baseline/BaselineClient.hpp"

#include "Application.hpp"
#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "singletons/Paths.hpp"
#include "util/CombinePath.hpp"
#include "util/PostToThread.hpp"

#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QNetworkReply>
#include <QStringList>
#include <QUrl>
#include <QUrlQuery>

#include <memory>
#include <utility>

namespace chatterino {
namespace {

constexpr int REQUEST_TIMEOUT_MS = 20000;
constexpr qsizetype CONFIG_MAX_BYTES = 64 * 1024;
constexpr qsizetype BANS_MAX_BYTES = 4 * 1024 * 1024;
constexpr qsizetype SMALL_MAX_BYTES = 256 * 1024;

void setError(QString *error, const QString &message)
{
    if (error != nullptr)
    {
        *error = message;
    }
}

QString errorStringFromJson(const QByteArray &body)
{
    const auto document = QJsonDocument::fromJson(body);
    if (!document.isObject())
    {
        return {};
    }
    const auto error = document.object().value(QStringLiteral("error"));
    if (!error.isString())
    {
        return {};
    }
    return error.toString().trimmed();
}

struct Transport {
    bool ok = false;
    QString error;
    QByteArray body;
};

Transport inspectTransport(const NetworkResult &result)
{
    Transport transport;
    transport.body = result.getData();
    const int status = result.status().value_or(0);
    if (status == 401 ||
        result.error() == QNetworkReply::AuthenticationRequiredError)
    {
        transport.error = QStringLiteral("Service rejected the key.");
        return transport;
    }
    if (result.error() == QNetworkReply::ProtocolFailure)
    {
        transport.error = QStringLiteral("The response was too large.");
        return transport;
    }
    if (status == 0)
    {
        transport.error = QStringLiteral("Service unreachable.");
        return transport;
    }
    if (status < 200 || status >= 300)
    {
        const auto message = errorStringFromJson(transport.body);
        transport.error =
            message.isEmpty()
                ? QStringLiteral("Service returned HTTP %1.").arg(status)
                : message;
        return transport;
    }

    transport.ok = true;
    return transport;
}

QUrl makeApiUrl(const QString &base, const QString &path,
                const QUrlQuery &query);

QUrl makeApiUrl(const QString &base, const QString &path)
{
    return makeApiUrl(base, path, QUrlQuery());
}

QUrl makeApiUrl(const QString &base, const QString &path,
                const QUrlQuery &query)
{
    QUrl url(base);
    auto fullPath = url.path();
    while (fullPath.endsWith(QLatin1Char('/')))
    {
        fullPath.chop(1);
    }
    fullPath += path;
    url.setPath(fullPath);
    if (!query.isEmpty())
    {
        url.setQuery(query);
    }
    return url;
}

QByteArray authorizationHeader(const BaselineServiceConfig &config)
{
    return QByteArrayLiteral("Bearer ") + config.key.toUtf8();
}

QString formatStatusLine(const QJsonObject &object)
{
    const auto error = object.value(QStringLiteral("error"));
    if (!object.contains(QStringLiteral("authorized")) &&
        !object.contains(QStringLiteral("channels")) && error.isString() &&
        !error.toString().trimmed().isEmpty())
    {
        return error.toString().trimmed();
    }

    if (object.contains(QStringLiteral("authorized")) &&
        !object.value(QStringLiteral("authorized")).toBool())
    {
        return QStringLiteral("Service online - not authorized");
    }

    QStringList names;
    const auto channels = object.value(QStringLiteral("channels")).toArray();
    for (const auto &value : channels)
    {
        if (!value.isObject())
        {
            continue;
        }
        const auto channel = value.toObject();
        const auto login =
            channel.value(QStringLiteral("login")).toString().trimmed();
        if (login.isEmpty())
        {
            continue;
        }
        const auto subscription =
            channel.value(QStringLiteral("subscription")).toString().trimmed();
        if (subscription.isEmpty() ||
            subscription.compare(QStringLiteral("enabled"),
                                 Qt::CaseInsensitive) == 0)
        {
            names.append(login);
        }
        else
        {
            names.append(QStringLiteral("%1 (%2)").arg(login, subscription));
        }
    }

    if (names.isEmpty())
    {
        return QStringLiteral("Service online - not watching any channels");
    }
    return QStringLiteral("Service online - watching %1")
        .arg(names.join(QStringLiteral(", ")));
}

BaselineBan parseBan(const QJsonObject &object)
{
    BaselineBan ban;
    ban.id = object.value(QStringLiteral("id")).toString();
    ban.ts = object.value(QStringLiteral("ts")).toString();
    ban.channelLogin = object.value(QStringLiteral("channel_login")).toString();
    ban.channelId = object.value(QStringLiteral("channel_id")).toString();
    ban.userLogin = object.value(QStringLiteral("user_login")).toString();
    ban.userId = object.value(QStringLiteral("user_id")).toString();
    ban.message = object.value(QStringLiteral("message")).toString();
    ban.banOk = object.value(QStringLiteral("ban_ok")).toBool();
    const auto error = object.value(QStringLiteral("error"));
    if (error.isString())
    {
        ban.error = error.toString();
    }
    ban.unbanned = object.value(QStringLiteral("unbanned")).toBool();
    return ban;
}

BaselineBansResponse parseBansResult(const NetworkResult &result)
{
    BaselineBansResponse response;
    const auto transport = inspectTransport(result);
    if (!transport.ok)
    {
        response.error = transport.error;
        return response;
    }

    const auto document = QJsonDocument::fromJson(transport.body);
    if (!document.isObject())
    {
        response.error =
            QStringLiteral("The service returned data that could not be read.");
        return response;
    }

    const auto object = document.object();
    const auto bans = object.value(QStringLiteral("bans"));
    if (!bans.isArray())
    {
        const auto message = errorStringFromJson(transport.body);
        response.error =
            message.isEmpty()
                ? QStringLiteral("The service returned data that could not "
                                 "be read.")
                : message;
        return response;
    }

    response.ok = true;
    const auto rows = bans.toArray();
    response.bans.reserve(rows.size());
    for (const auto &value : rows)
    {
        if (!value.isObject())
        {
            continue;
        }
        auto ban = parseBan(value.toObject());
        if (ban.id.isEmpty())
        {
            continue;
        }
        response.bans.append(std::move(ban));
    }
    return response;
}

BaselineStatusResponse parseStatusResult(const NetworkResult &result)
{
    BaselineStatusResponse response;
    const auto transport = inspectTransport(result);
    if (!transport.ok)
    {
        response.line = transport.error;
        return response;
    }

    const auto document = QJsonDocument::fromJson(transport.body);
    if (!document.isObject())
    {
        response.line =
            QStringLiteral("The service returned data that could not be read.");
        return response;
    }
    response.line = formatStatusLine(document.object());
    return response;
}

BaselineUnbanResponse parseUnbanResult(const NetworkResult &result)
{
    BaselineUnbanResponse response;
    const auto transport = inspectTransport(result);
    if (!transport.ok)
    {
        response.error = transport.error;
        return response;
    }

    const auto document = QJsonDocument::fromJson(transport.body);
    if (!document.isObject())
    {
        response.error =
            QStringLiteral("The service returned data that could not be read.");
        return response;
    }

    const auto object = document.object();
    response.ok = object.value(QStringLiteral("ok")).toBool();
    if (!response.ok)
    {
        response.error =
            object.value(QStringLiteral("error")).toString().trimmed();
        if (response.error.isEmpty())
        {
            response.error =
                QStringLiteral("The service did not unban this user.");
        }
    }
    return response;
}

template <typename Parse, typename Done>
void executeParsed(NetworkRequest request, Parse parse, Done onDone)
{
    using Result = decltype(parse(std::declval<const NetworkResult &>()));
    auto callback =
        std::make_shared<std::function<void(Result)>>(std::move(onDone));
    auto handle = [parse = std::move(parse),
                   callback](const NetworkResult &result) {
        auto parsed = parse(result);
        runInGuiThread([callback, parsed = std::move(parsed)]() mutable {
            if (*callback)
            {
                (*callback)(std::move(parsed));
                *callback = nullptr;
            }
        });
    };

    std::move(request).onSuccess(handle).onError(handle).execute();
}

NetworkRequest authorizedGet(const QUrl &url,
                             const BaselineServiceConfig &config,
                             qsizetype maximumBytes)
{
    return NetworkRequest(url, NetworkRequestType::Get)
        .header("Authorization", authorizationHeader(config))
        .header("Accept", "application/json")
        .timeout(REQUEST_TIMEOUT_MS)
        .maximumResponseSize(maximumBytes)
        .concurrent();
}

}  // namespace

std::optional<BaselineServiceConfig> loadBaselineServiceConfig(QString *error)
{
    auto *app = tryGetApp();
    if (app == nullptr)
    {
        setError(error,
                 QStringLiteral("baseline-service.json could not be read."));
        return std::nullopt;
    }

    const auto &paths = app->getPaths();
    const auto fileName = QStringLiteral("baseline-service.json");
    const QStringList candidates{
        combinePath(paths.settingsDirectory, fileName),
        combinePath(paths.rootAppDataDirectory, fileName),
    };

    QString path;
    for (const auto &candidate : candidates)
    {
        if (QFileInfo::exists(candidate) && QFileInfo(candidate).isFile())
        {
            path = candidate;
            break;
        }
    }
    if (path.isEmpty())
    {
        setError(error, QStringLiteral("baseline-service.json was not found "
                                       "in the Alpharino settings folder."));
        return std::nullopt;
    }

    QFileInfo info(path);
    if (info.size() > CONFIG_MAX_BYTES)
    {
        setError(error, QStringLiteral("baseline-service.json is not valid."));
        return std::nullopt;
    }

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
    {
        setError(error,
                 QStringLiteral("baseline-service.json could not be read."));
        return std::nullopt;
    }
    const auto bytes = file.readAll();

    const auto document = QJsonDocument::fromJson(bytes);
    if (document.isNull())
    {
        setError(error,
                 QStringLiteral("baseline-service.json is not valid JSON."));
        return std::nullopt;
    }
    if (!document.isObject())
    {
        setError(error, QStringLiteral("baseline-service.json is not valid."));
        return std::nullopt;
    }

    const auto object = document.object();
    const auto urlText =
        object.value(QStringLiteral("url")).toString().trimmed();
    const auto keyText =
        object.value(QStringLiteral("key")).toString().trimmed();
    if (urlText.isEmpty() || keyText.isEmpty())
    {
        setError(error, QStringLiteral(
                            "baseline-service.json needs a url and a key."));
        return std::nullopt;
    }

    QUrl url(urlText);
    url.setQuery(QString());
    url.setFragment(QString());
    if (!url.userInfo().isEmpty() || !url.isValid() || url.scheme().isEmpty() ||
        url.host().isEmpty())
    {
        setError(error,
                 QStringLiteral(
                     "baseline-service.json has a url that is not valid."));
        return std::nullopt;
    }
    const auto scheme = url.scheme().toLower();
    if (scheme != QLatin1String("https") && scheme != QLatin1String("http"))
    {
        setError(error,
                 QStringLiteral(
                     "baseline-service.json has a url that is not valid."));
        return std::nullopt;
    }

    BaselineServiceConfig config;
    config.baseUrl = url.toString(QUrl::RemoveQuery | QUrl::RemoveFragment);
    while (config.baseUrl.endsWith(QLatin1Char('/')))
    {
        config.baseUrl.chop(1);
    }
    config.key = keyText;
    return config;
}

void requestBaselineBans(const BaselineServiceConfig &config,
                         std::function<void(BaselineBansResponse)> onDone)
{
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("limit"), QStringLiteral("500"));
    const auto url =
        makeApiUrl(config.baseUrl, QStringLiteral("/api/bans"), query);
    executeParsed(authorizedGet(url, config, BANS_MAX_BYTES), parseBansResult,
                  std::move(onDone));
}

void requestBaselineStatus(const BaselineServiceConfig &config,
                           std::function<void(BaselineStatusResponse)> onDone)
{
    const auto url = makeApiUrl(config.baseUrl, QStringLiteral("/api/status"));
    executeParsed(authorizedGet(url, config, SMALL_MAX_BYTES),
                  parseStatusResult, std::move(onDone));
}

void requestBaselineUnban(const BaselineServiceConfig &config,
                          const QString &banId,
                          std::function<void(BaselineUnbanResponse)> onDone)
{
    const auto url = makeApiUrl(config.baseUrl, QStringLiteral("/api/unban"));
    auto request = NetworkRequest(url, NetworkRequestType::Post)
                       .header("Authorization", authorizationHeader(config))
                       .timeout(REQUEST_TIMEOUT_MS)
                       .maximumResponseSize(SMALL_MAX_BYTES)
                       .json(QJsonObject{{QStringLiteral("id"), banId}})
                       .concurrent();
    executeParsed(std::move(request), parseUnbanResult, std::move(onDone));
}

}  // namespace chatterino
