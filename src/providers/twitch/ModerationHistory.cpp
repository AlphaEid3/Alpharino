// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/twitch/ModerationHistory.hpp"

#include "Application.hpp"
#include "singletons/Paths.hpp"
#include "util/PostToThread.hpp"

#include <QFile>
#include <QMutex>
#include <QMutexLocker>
#include <QSaveFile>
#include <QTimer>
#include <QtConcurrent>

#include <algorithm>
#include <atomic>
#include <utility>

namespace chatterino::moderation_history {
namespace {

constexpr int kSaveDelayMs = 1500;

class Store;
Store &store();

class Store
{
public:
    void ensureLoaded()
    {
        if (this->loadState_.load() != 0)
        {
            return;
        }
        int expected = 0;
        if (!this->loadState_.compare_exchange_strong(expected, 1))
        {
            return;
        }

        const auto path = this->path();
        std::ignore = QtConcurrent::run([path] {
            QVector<Event> loaded;
            QFile file(path);
            if (!path.isEmpty() && file.open(QIODevice::ReadOnly))
            {
                loaded = pruneEvents(eventsFromJson(file.readAll()),
                                     QDateTime::currentDateTimeUtc());
            }
            runInGuiThread([loaded = std::move(loaded)]() mutable {
                store().finishLoad(std::move(loaded));
            });
        });
    }

    void finishLoad(QVector<Event> loaded)
    {
        QVector<std::function<void()>> waiters;
        bool changed = false;
        {
            const QMutexLocker lock(&this->mutex_);
            const auto fromFile = loaded.size();
            for (auto &event : this->pending_)
            {
                changed =
                    this->insertLocked(std::move(event), loaded) || changed;
            }
            this->pending_.clear();
            auto pruned = pruneEvents(std::move(loaded),
                                      QDateTime::currentDateTimeUtc());
            changed = changed || pruned.size() != fromFile;
            this->events_ = std::move(pruned);
            this->ready_ = true;
            waiters.swap(this->waiters_);
        }
        if (changed)
        {
            this->scheduleSave();
        }
        for (auto &waiter : waiters)
        {
            waiter();
        }
    }

    void record(Event event)
    {
        event.login = event.login.trimmed().toLower();
        event.channel = event.channel.trimmed().toLower();
        event.reason = event.reason.trimmed();
        event.reason.truncate(200);
        if (event.login.isEmpty() || event.channel.isEmpty() || !event.at.isValid())
        {
            return;
        }
        event.at = event.at.toUTC();

        this->ensureLoaded();
        bool schedule = false;
        {
            const QMutexLocker lock(&this->mutex_);
            if (!this->ready_)
            {
                this->pending_.push_back(std::move(event));
                return;
            }
            if (this->insertLocked(std::move(event), this->events_))
            {
                this->events_ =
                    pruneEvents(std::move(this->events_),
                                QDateTime::currentDateTimeUtc());
                schedule = true;
            }
        }
        if (schedule)
        {
            this->scheduleSave();
        }
    }

    QVector<Event> lookup(const QString &userId, const QString &login) const
    {
        const auto normalized = login.trimmed().toLower();
        const QMutexLocker lock(&this->mutex_);
        QVector<Event> matches;
        for (const auto &event : this->events_)
        {
            const bool idMatch =
                !userId.isEmpty() && !event.userId.isEmpty() &&
                event.userId == userId;
            const bool loginMatch = !normalized.isEmpty() &&
                                    event.login.compare(normalized,
                                                        Qt::CaseInsensitive) == 0;
            if (!idMatch && !loginMatch)
            {
                continue;
            }
            if (!userId.isEmpty() && !event.userId.isEmpty() &&
                event.userId != userId && !loginMatch)
            {
                continue;
            }
            matches.push_back(event);
        }
        std::sort(matches.begin(), matches.end(),
                  [](const Event &left, const Event &right) {
                      return left.at > right.at;
                  });
        return matches;
    }

    bool ready() const
    {
        const QMutexLocker lock(&this->mutex_);
        return this->ready_;
    }

    void whenReady(std::function<void()> callback)
    {
        this->ensureLoaded();
        bool runNow = false;
        {
            const QMutexLocker lock(&this->mutex_);
            if (this->ready_)
            {
                runNow = true;
            }
            else
            {
                this->waiters_.push_back(std::move(callback));
            }
        }
        if (runNow)
        {
            runInGuiThread(std::move(callback));
        }
    }

private:
    QString path() const
    {
        auto *app = tryGetApp();
        if (app == nullptr)
        {
            return {};
        }
        return app->getPaths().settingsDirectory +
               QStringLiteral("/moderation-history.json");
    }

    bool insertLocked(Event event, QVector<Event> &into)
    {
        for (auto &existing : into)
        {
            if (!eventsMatch(existing, event))
            {
                continue;
            }
            if (existing.reason.isEmpty() && !event.reason.isEmpty())
            {
                existing.reason = event.reason;
                return true;
            }
            if (existing.userId.isEmpty() && !event.userId.isEmpty())
            {
                existing.userId = event.userId;
                return true;
            }
            if (existing.durationSeconds <= 0 && event.durationSeconds > 0)
            {
                existing.durationSeconds = event.durationSeconds;
                return true;
            }
            return false;
        }
        into.push_back(std::move(event));
        return true;
    }

    void scheduleSave()
    {
        bool expected = false;
        if (!this->saveScheduled_.compare_exchange_strong(expected, true))
        {
            return;
        }
        postToThread([] {
            QTimer::singleShot(kSaveDelayMs, [] {
                store().flush();
            });
        });
    }

    void flush()
    {
        this->saveScheduled_.store(false);
        QByteArray bytes;
        QString filePath;
        {
            const QMutexLocker lock(&this->mutex_);
            if (!this->ready_)
            {
                return;
            }
            bytes = eventsToJson(this->events_);
            filePath = this->path();
        }
        if (filePath.isEmpty())
        {
            return;
        }
        std::ignore = QtConcurrent::run([bytes = std::move(bytes),
                                         filePath = std::move(filePath)] {
            QSaveFile file(filePath);
            if (!file.open(QIODevice::WriteOnly))
            {
                return;
            }
            if (file.write(bytes) != bytes.size() || !file.commit())
            {
                file.cancelWriting();
            }
        });
    }

    mutable QMutex mutex_;
    QVector<Event> events_;
    QVector<Event> pending_;
    QVector<std::function<void()>> waiters_;
    std::atomic<int> loadState_{0};
    std::atomic<bool> saveScheduled_{false};
    bool ready_ = false;
};

Store &store()
{
    static Store instance;
    return instance;
}

}  // namespace

void record(Event event)
{
    store().record(std::move(event));
}

QVector<Event> lookup(const QString &userId, const QString &login)
{
    store().ensureLoaded();
    return store().lookup(userId, login);
}

bool isReady()
{
    return store().ready();
}

void whenReady(std::function<void()> callback)
{
    store().whenReady(std::move(callback));
}

}  // namespace chatterino::moderation_history
