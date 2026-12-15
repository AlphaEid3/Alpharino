// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/twitch/PublicLogArchive.hpp"

#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "util/PostToThread.hpp"

#include <QHash>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>
#include <memory>

namespace chatterino::public_logs {
namespace {

constexpr int kProbeTimeoutMs = 8000;
constexpr int kRequestTimeoutMs = 15000;
constexpr qsizetype kProbeMaxBytes = 4096;
constexpr qsizetype kListMaxBytes = 2 * 1024 * 1024;
constexpr qsizetype kPageMaxBytes = 4 * 1024 * 1024;
constexpr int kOldestMonthAttempts = 6;

enum class Probe { Pending, Covered, Absent, Failed };

struct ChosenSource {
    QString baseUrl;
    bool byUserId = false;
    QString userId;
};

struct Coverage {
    bool started = false;
    QVector<Probe> probes;
    QVector<std::function<void()>> waiters;
};

QString normalized(const QString &login)
{
    return login.trimmed().toLower();
}

QString userKey(const QString &channel, const QString &user)
{
    return normalized(channel) + QLatin1Char('\n') + normalized(user);
}

QString percent(const QString &text)
{
    return QString::fromUtf8(QUrl::toPercentEncoding(text));
}

QHash<QString, Coverage> &coverageJobs()
{
    static QHash<QString, Coverage> jobs;
    return jobs;
}

QHash<QString, Probe> &coverageMemory()
{
    static QHash<QString, Probe> memory;
    return memory;
}

QString memoryKey(const QString &archiveId, const QString &channel)
{
    return archiveId + QLatin1Char('\n') + normalized(channel);
}

QHash<QString, ChosenSource> &chosenSources()
{
    static QHash<QString, ChosenSource> chosen;
    return chosen;
}

bool coveredStatus(int status)
{
    return status == 200 || status == 301 || status == 302 || status == 303 ||
           status == 307 || status == 308;
}

Probe probeFromStatus(std::optional<int> status)
{
    const auto code = status.value_or(0);
    if (coveredStatus(code))
    {
        return Probe::Covered;
    }
    if (code == 404)
    {
        return Probe::Absent;
    }
    return Probe::Failed;
}

void deliverError(ErrorCallback onError, Status status, QString message)
{
    runInGuiThread([onError = std::move(onError), status,
                    message = std::move(message)]() mutable {
        if (onError)
        {
            onError(status, std::move(message));
        }
    });
}

struct NextArchive {
    enum class Kind { Wait, Found, Done };
    Kind kind = Kind::Done;
    int index = -1;
};

NextArchive nextCovered(const Coverage &job, int after)
{
    for (int i = std::max(after, 0); i < job.probes.size(); ++i)
    {
        if (job.probes.at(i) == Probe::Pending)
        {
            return {NextArchive::Kind::Wait, i};
        }
        if (job.probes.at(i) == Probe::Covered)
        {
            return {NextArchive::Kind::Found, i};
        }
    }
    return {};
}

bool anyFailed(const Coverage &job)
{
    return std::any_of(job.probes.cbegin(), job.probes.cend(), [](Probe probe) {
        return probe == Probe::Failed;
    });
}

bool anyCovered(const Coverage &job)
{
    return std::any_of(job.probes.cbegin(), job.probes.cend(), [](Probe probe) {
        return probe == Probe::Covered;
    });
}

void pumpCoverage(const QString &channel);

void rememberProbe(const QString &archiveId, const QString &channel,
                   Probe probe)
{
    if (probe != Probe::Covered && probe != Probe::Absent)
    {
        return;
    }
    coverageMemory().insert(memoryKey(archiveId, channel), probe);
}

void finishProbe(const QString &channel, int index, Probe probe)
{
    auto &job = coverageJobs()[channel];
    if (index < 0 || index >= job.probes.size())
    {
        return;
    }
    job.probes[index] = probe;
    rememberProbe(archives().at(index).id, channel, probe);
    pumpCoverage(channel);
}

void startProbe(const QString &channel, int index)
{
    const auto &archive = archives().at(index);
    const auto url = archive.baseUrl + QStringLiteral("/channel/") +
                     percent(normalized(channel));
    NetworkRequest(url)
        .timeout(kProbeTimeoutMs)
        .maximumResponseSize(kProbeMaxBytes)
        .followRedirects(false)
        .concurrent()
        .header("User-Agent", "Alpharino")
        .onSuccess([channel, index](const NetworkResult &result) {
            const auto probe = probeFromStatus(result.status());
            runInGuiThread([channel, index, probe] {
                finishProbe(channel, index, probe);
            });
        })
        .onError([channel, index](const NetworkResult &result) {
            const auto probe = probeFromStatus(result.status());
            runInGuiThread([channel, index, probe] {
                finishProbe(channel, index, probe);
            });
        })
        .execute();
}

void ensureCoverage(const QString &channel, std::function<void()> waiter)
{
    const auto key = normalized(channel);
    auto &job = coverageJobs()[key];
    if (!job.started)
    {
        job.started = true;
        job.probes.resize(archives().size());
        for (int i = 0; i < archives().size(); ++i)
        {
            const auto remembered = coverageMemory().value(
                memoryKey(archives().at(i).id, key), Probe::Pending);
            job.probes[i] =
                remembered == Probe::Pending ? Probe::Pending : remembered;
        }
        for (int i = 0; i < job.probes.size(); ++i)
        {
            if (job.probes.at(i) == Probe::Pending)
            {
                startProbe(key, i);
            }
        }
    }
    job.waiters.push_back(std::move(waiter));
    pumpCoverage(key);
}

void pumpCoverage(const QString &channel)
{
    auto &job = coverageJobs()[channel];
    if (job.waiters.isEmpty())
    {
        return;
    }
    auto waiters = std::move(job.waiters);
    job.waiters.clear();
    for (auto &waiter : waiters)
    {
        waiter();
    }
}

struct MonthRequest {
    QString channel;
    QString user;
    QString userId;
    MonthsCallback onSuccess;
    ErrorCallback onError;
    /// A list call failed or returned data that was not a month index.
    /// Shared across the archive walk so a later archive can still succeed.
    std::shared_ptr<bool> listFailed = std::make_shared<bool>(false);
};

void requestMonthList(const MonthRequest &request, int after);

void failMonths(const MonthRequest &request, Status status,
                const QString &message)
{
    if (request.onError)
    {
        request.onError(status, message);
    }
}

void requestMonthListOn(const MonthRequest &request, int archiveIndex,
                        bool byUserId)
{
    const auto &archive = archives().at(archiveIndex);
    QUrl url(archive.baseUrl + QStringLiteral("/list"));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("channel"), normalized(request.channel));
    if (byUserId)
    {
        query.addQueryItem(QStringLiteral("userid"), request.userId);
    }
    else
    {
        query.addQueryItem(QStringLiteral("user"), normalized(request.user));
    }
    url.setQuery(query);

    NetworkRequest(url)
        .timeout(kRequestTimeoutMs)
        .maximumResponseSize(kListMaxBytes)
        .followRedirects(false)
        .concurrent()
        .header("User-Agent", "Alpharino")
        .onSuccess(
            [request, archiveIndex, byUserId](const NetworkResult &result) {
                QString error;
                auto parsed = parseMonthList(result.getData(), &error);
                runInGuiThread([request, archiveIndex, byUserId,
                                parsed = std::move(parsed)]() mutable {
                    if (!parsed || parsed->isEmpty())
                    {
                        if (!parsed && request.listFailed)
                        {
                            *request.listFailed = true;
                        }
                        requestMonthList(request, archiveIndex + 1);
                        return;
                    }
                    ChosenSource chosen;
                    chosen.baseUrl = archives().at(archiveIndex).baseUrl;
                    chosen.byUserId = byUserId;
                    chosen.userId = request.userId;
                    chosenSources().insert(
                        userKey(request.channel, request.user), chosen);
                    if (request.onSuccess)
                    {
                        request.onSuccess(std::move(*parsed));
                    }
                });
            })
        .onError(
            [request, archiveIndex, byUserId](const NetworkResult &result) {
                const auto status = result.status().value_or(0);
                runInGuiThread([request, archiveIndex, byUserId, status] {
                    const bool missing = status == 404 || status == 403;
                    if (missing && !byUserId && !request.userId.isEmpty())
                    {
                        requestMonthListOn(request, archiveIndex, true);
                        return;
                    }
                    if (missing)
                    {
                        requestMonthList(request, archiveIndex + 1);
                        return;
                    }
                    if (request.listFailed)
                    {
                        *request.listFailed = true;
                    }
                    requestMonthList(request, archiveIndex + 1);
                });
            })
        .execute();
}

void requestMonthList(const MonthRequest &request, int after)
{
    const auto key = normalized(request.channel);
    auto &job = coverageJobs()[key];
    const auto next = nextCovered(job, after);
    if (next.kind == NextArchive::Kind::Wait)
    {
        job.waiters.push_back([request, after] {
            requestMonthList(request, after);
        });
        return;
    }
    if (next.kind == NextArchive::Kind::Done)
    {
        // Covered archives that do not have this user are not "no logs for
        // the channel". That string is only for when every archive 404s the
        // channel itself.
        if (anyCovered(job))
        {
            if (request.listFailed && *request.listFailed)
            {
                failMonths(request, Status::Failed,
                           QStringLiteral("Public logs couldn't be loaded."));
                return;
            }
            if (request.onSuccess)
            {
                request.onSuccess({});
            }
            return;
        }
        if (anyFailed(job))
        {
            failMonths(request, Status::Failed,
                       QStringLiteral("Public logs couldn't be loaded."));
            return;
        }
        failMonths(request, Status::NotLogged,
                   QStringLiteral("No public logs for this channel"));
        return;
    }
    requestMonthListOn(request, next.index, false);
}

void beginMonthList(MonthRequest request)
{
    // Copy before the call. The lambda moves request, and argument order is
    // unspecified, so reading request.channel in the same call can see it empty.
    const auto channel = request.channel;
    const auto user = request.user;
    if (normalized(channel).isEmpty() || normalized(user).isEmpty())
    {
        failMonths(request, Status::Failed,
                   QStringLiteral("Public logs need a channel and a user."));
        return;
    }
    ensureCoverage(channel, [request = std::move(request)]() mutable {
        requestMonthList(request, 0);
    });
}

void loadPageAt(const QString &baseUrl, bool byUserId, const QString &userId,
                const QString &channel, const QString &user, Month month,
                int offset, int limit, bool newestFirst, PageCallback onSuccess,
                ErrorCallback onError)
{
    const auto channelLogin = normalized(channel);
    const auto userLogin = normalized(user);
    const auto who = byUserId ? QStringLiteral("userid/") + percent(userId)
                              : QStringLiteral("user/") + percent(userLogin);
    const auto path = QStringLiteral("/channel/%1/%2/%3/%4")
                          .arg(percent(channelLogin), who)
                          .arg(month.year)
                          .arg(month.month);
    QUrl url(baseUrl);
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
        .timeout(kRequestTimeoutMs)
        .maximumResponseSize(kPageMaxBytes)
        .followRedirects(false)
        .concurrent()
        .header("User-Agent", "Alpharino")
        .onSuccess([onSuccess, onError](const NetworkResult &result) {
            QString error;
            auto parsed = parseMessagePage(result.getData(), &error);
            runInGuiThread([parsed = std::move(parsed),
                            error = std::move(error), onSuccess,
                            onError]() mutable {
                if (!parsed)
                {
                    if (onError)
                    {
                        onError(
                            Status::Failed,
                            error.isEmpty()
                                ? QStringLiteral(
                                      "The log service returned invalid data.")
                                : error);
                    }
                    return;
                }
                if (onSuccess)
                {
                    onSuccess(std::move(*parsed));
                }
            });
        })
        .onError([onSuccess, onError](const NetworkResult &result) {
            const bool missing = result.status() == 404;
            runInGuiThread([missing, onSuccess = std::move(onSuccess),
                            onError = std::move(onError)]() mutable {
                if (missing)
                {
                    if (onSuccess)
                    {
                        onSuccess(Page{});
                    }
                    return;
                }
                if (onError)
                {
                    onError(Status::Failed,
                            QStringLiteral("Public logs couldn't be loaded."));
                }
            });
        })
        .execute();
}

const ChatLine *earliestLine(const Page &page)
{
    const ChatLine *chosen = nullptr;
    for (const auto &line : page.messages)
    {
        if (line.text.trimmed().isEmpty() || !line.sentAt.isValid())
        {
            continue;
        }
        if (chosen == nullptr || line.sentAt < chosen->sentAt)
        {
            chosen = &line;
        }
    }
    return chosen;
}

void walkOldest(const ChosenSource &source, const QString &channel,
                const QString &user, QVector<Month> months, int index,
                int attemptsLeft, OldestCallback onFound, ErrorCallback onError)
{
    if (attemptsLeft <= 0 || index < 0 || index >= months.size())
    {
        if (onFound)
        {
            onFound(std::nullopt);
        }
        return;
    }
    const auto month = months.at(index);
    auto kept = std::make_shared<QVector<Month>>(std::move(months));
    loadPageAt(
        source.baseUrl, source.byUserId, source.userId, channel, user, month, 0,
        40, false,
        [source, channel, user, kept, index, attemptsLeft, onFound,
         onError](Page page) {
            if (const auto *line = earliestLine(page))
            {
                if (onFound)
                {
                    onFound(*line);
                }
                return;
            }
            walkOldest(source, channel, user, *kept, index - 1,
                       attemptsLeft - 1, onFound, onError);
        },
        [source, channel, user, kept, index, attemptsLeft, onFound, onError](
            Status status, QString message) {
            if (status == Status::Failed && attemptsLeft <= 1)
            {
                if (onError)
                {
                    onError(status, std::move(message));
                }
                return;
            }
            walkOldest(source, channel, user, *kept, index - 1,
                       attemptsLeft - 1, onFound, onError);
        });
}

}  // namespace

const QVector<Archive> &archives()
{
    // Checked 2026-12-15 against live /channel/{name} and /list.
    // spanix.team logs jynxzi and hivise (about 79k channels) and answers
    // quickly. twitchmetrics.xyz is the large mechoriet logger. cyex.app
    // overlaps those two. logs.ivr.fi is the usual rustlog instance but it
    // does not log jynxzi or hivise, and its list calls were timing out.
    // magichack and jimmyboy are small extras for channels the others miss.
    static const QVector<Archive> list{
        {QStringLiteral("spanix"), QStringLiteral("https://logs.spanix.team")},
        {QStringLiteral("twitchmetrics"),
         QStringLiteral("https://logs.twitchmetrics.xyz")},
        {QStringLiteral("cyex"), QStringLiteral("https://logs.cyex.app")},
        {QStringLiteral("ivr"), QStringLiteral("https://logs.ivr.fi")},
        {QStringLiteral("magichack"),
         QStringLiteral("https://logs.magichack.xyz")},
        {QStringLiteral("jimmyboy"),
         QStringLiteral("https://logs.jimmyboy.dev")},
    };
    return list;
}

void loadMonths(const QString &channel, const QString &user,
                MonthsCallback onSuccess, ErrorCallback onError)
{
    loadMonths(channel, user, {}, std::move(onSuccess), std::move(onError));
}

void loadMonths(const QString &channel, const QString &user,
                const QString &userId, MonthsCallback onSuccess,
                ErrorCallback onError)
{
    MonthRequest request;
    request.channel = channel;
    request.user = user;
    request.userId = userId.trimmed();
    request.onSuccess = std::move(onSuccess);
    request.onError = std::move(onError);
    beginMonthList(std::move(request));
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

    const auto key = userKey(channel, user);
    // Copy before either callback is built. Argument order is unspecified,
    // so moving onError into both sites can leave one of them empty.
    auto pageError = onError;
    auto start = std::make_shared<std::function<void()>>();
    *start = [key, channel, user, month, offset, limit, newestFirst,
              onSuccess = std::move(onSuccess),
              onError = std::move(pageError)]() mutable {
        const auto it = chosenSources().constFind(key);
        if (it == chosenSources().cend())
        {
            if (onError)
            {
                onError(Status::Failed,
                        QStringLiteral("Public logs couldn't be loaded."));
            }
            return;
        }
        loadPageAt(it->baseUrl, it->byUserId, it->userId, channel, user, month,
                   offset, limit, newestFirst, std::move(onSuccess),
                   std::move(onError));
    };

    if (chosenSources().contains(key))
    {
        (*start)();
        return;
    }

    loadMonths(
        channel, user,
        [start](QVector<Month>) {
            if (start)
            {
                (*start)();
            }
        },
        std::move(onError));
}

void loadOldestMessage(const QString &channel, const QString &user,
                       const QString &userId, OldestCallback onFound,
                       ErrorCallback onError)
{
    // Copy both callbacks before the call. Moving one std::function into two
    // arguments depends on evaluation order and can leave the walk with no
    // error callback.
    auto listedError = onError;
    auto walkedError = onError;
    auto found = std::move(onFound);
    loadMonths(
        channel, user, userId,
        [channel, user, onFound = std::move(found),
         onError = std::move(walkedError)](QVector<Month> months) mutable {
            if (months.isEmpty())
            {
                if (onFound)
                {
                    onFound(std::nullopt);
                }
                return;
            }
            const auto key = userKey(channel, user);
            const auto it = chosenSources().constFind(key);
            if (it == chosenSources().cend())
            {
                if (onError)
                {
                    onError(Status::Failed,
                            QStringLiteral("Public logs couldn't be loaded."));
                }
                return;
            }
            const auto oldest = static_cast<int>(months.size()) - 1;
            walkOldest(*it, channel, user, std::move(months), oldest,
                       kOldestMonthAttempts, onFound, onError);
        },
        std::move(listedError));
}

}  // namespace chatterino::public_logs
