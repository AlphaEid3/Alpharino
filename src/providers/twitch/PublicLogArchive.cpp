// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/twitch/PublicLogArchive.hpp"

#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "util/PostToThread.hpp"

#include <QCoreApplication>
#include <QHash>
#include <QMutex>
#include <QMutexLocker>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

namespace chatterino::public_logs {
namespace {

constexpr int kTimeoutMs = 20000;
constexpr qsizetype kMaxBytes = 4 * 1024 * 1024;
const auto kBase = QStringLiteral("https://logs.ivr.fi");

QString normalized(const QString &login)
{
    return login.trimmed().toLower();
}

QString cacheKey(const QString &channel, const QString &user)
{
    return normalized(channel) + QLatin1Char('\n') + normalized(user);
}

struct CachedMonths {
    bool notLogged = false;
    QVector<Month> months;
};

struct MonthCache {
    QMutex mutex;
    QHash<QString, CachedMonths> entries;
};

MonthCache &monthCache()
{
    static MonthCache cache;
    return cache;
}

std::optional<CachedMonths> cachedMonths(const QString &key)
{
    auto &cache = monthCache();
    const QMutexLocker lock(&cache.mutex);
    const auto it = cache.entries.constFind(key);
    if (it == cache.entries.cend())
    {
        return std::nullopt;
    }
    return *it;
}

void storeMonths(const QString &key, CachedMonths entry)
{
    auto &cache = monthCache();
    const QMutexLocker lock(&cache.mutex);
    cache.entries.insert(key, std::move(entry));
}

QString percent(const QString &text)
{
    return QString::fromUtf8(QUrl::toPercentEncoding(text));
}

void deliver(auto callback, auto value)
{
    if (auto *application = QCoreApplication::instance())
    {
        QTimer::singleShot(0, application,
                           [callback = std::move(callback),
                            value = std::move(value)]() mutable {
                               callback(std::move(value));
                           });
        return;
    }
    callback(std::move(value));
}

}  // namespace

void loadMonths(const QString &channel, const QString &user,
                MonthsCallback onSuccess, ErrorCallback onError)
{
    const auto key = cacheKey(channel, user);
    if (key.startsWith(QLatin1Char('\n')) || key.endsWith(QLatin1Char('\n')))
    {
        onError(Status::Failed,
                QStringLiteral("Public logs need a channel and a user."));
        return;
    }
    if (auto cached = cachedMonths(key))
    {
        if (cached->notLogged)
        {
            QTimer::singleShot(
                0, QCoreApplication::instance(),
                [onError = std::move(onError)]() mutable {
                    onError(Status::NotLogged,
                            QStringLiteral("No public logs for this channel"));
                });
            return;
        }
        deliver(std::move(onSuccess), std::move(cached->months));
        return;
    }

    QUrl url(kBase + QStringLiteral("/list"));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("channel"), normalized(channel));
    query.addQueryItem(QStringLiteral("user"), normalized(user));
    url.setQuery(query);

    NetworkRequest(url)
        .timeout(kTimeoutMs)
        .maximumResponseSize(kMaxBytes)
        .concurrent()
        .header("User-Agent", "Alpharino")
        .onSuccess([key, onSuccess = std::move(onSuccess),
                    onError](const NetworkResult &result) mutable {
            QString error;
            auto parsed = parseMonthList(result.getData(), &error);
            runInGuiThread([key, parsed = std::move(parsed),
                            error = std::move(error),
                            onSuccess = std::move(onSuccess),
                            onError = std::move(onError)]() mutable {
                if (!parsed)
                {
                    onError(Status::Failed,
                            error.isEmpty()
                                ? QStringLiteral(
                                      "The log index returned invalid data.")
                                : error);
                    return;
                }
                storeMonths(key, CachedMonths{false, *parsed});
                onSuccess(std::move(*parsed));
            });
        })
        .onError([key, onError = std::move(onError)](
                     const NetworkResult &result) mutable {
            const bool notLogged = result.status() == 404;
            runInGuiThread([key, notLogged,
                            onError = std::move(onError)]() mutable {
                if (notLogged)
                {
                    storeMonths(key, CachedMonths{true, {}});
                    onError(Status::NotLogged,
                            QStringLiteral("No public logs for this channel"));
                    return;
                }
                onError(Status::Failed,
                        QStringLiteral("Public logs couldn't be loaded."));
            });
        })
        .execute();
}

void loadPage(const QString &channel, const QString &user, Month month,
              int offset, int limit, bool newestFirst, PageCallback onSuccess,
              ErrorCallback onError)
{
    if (limit < 1)
    {
        limit = kPageLimit;
    }
    if (offset < 0)
    {
        offset = 0;
    }

    const auto channelLogin = normalized(channel);
    const auto userLogin = normalized(user);
    auto path = QStringLiteral("/channel/%1/user/%2/%3/%4")
                    .arg(percent(channelLogin), percent(userLogin))
                    .arg(month.year)
                    .arg(month.month);
    QUrl url(kBase);
    url.setPath(path);
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("json"), QStringLiteral("1"));
    query.addQueryItem(QStringLiteral("limit"), QString::number(limit));
    query.addQueryItem(QStringLiteral("offset"), QString::number(offset));
    if (newestFirst)
    {
        query.addQueryItem(QStringLiteral("reverse"), QStringLiteral("true"));
    }
    url.setQuery(query);

    NetworkRequest(url)
        .timeout(kTimeoutMs)
        .maximumResponseSize(kMaxBytes)
        .concurrent()
        .header("User-Agent", "Alpharino")
        .onSuccess([onSuccess = std::move(onSuccess),
                    onError](const NetworkResult &result) mutable {
            QString error;
            auto parsed = parseMessagePage(result.getData(), &error);
            runInGuiThread([parsed = std::move(parsed),
                            error = std::move(error),
                            onSuccess = std::move(onSuccess),
                            onError = std::move(onError)]() mutable {
                if (!parsed)
                {
                    onError(Status::Failed,
                            error.isEmpty()
                                ? QStringLiteral(
                                      "The log service returned invalid data.")
                                : error);
                    return;
                }
                onSuccess(std::move(*parsed));
            });
        })
        .onError([onSuccess = std::move(onSuccess),
                  onError =
                      std::move(onError)](const NetworkResult &result) mutable {
            const bool notLogged = result.status() == 404;
            runInGuiThread([notLogged, onSuccess = std::move(onSuccess),
                            onError = std::move(onError)]() mutable {
                if (notLogged)
                {
                    // This month is missing. The caller moves to the next one.
                    onSuccess(Page{});
                    return;
                }
                onError(Status::Failed,
                        QStringLiteral("Public logs couldn't be loaded."));
            });
        })
        .execute();
}

}  // namespace chatterino::public_logs
