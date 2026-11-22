// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "controllers/chat/EmoteUsageStats.hpp"

#include "Application.hpp"
#include "common/Channel.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "messages/Emote.hpp"
#include "messages/Message.hpp"
#include "messages/MessageElement.hpp"
#include "providers/twitch/TwitchAccount.hpp"
#include "singletons/Paths.hpp"
#include "util/PostToThread.hpp"

#include <QCoreApplication>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMenu>
#include <QSaveFile>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <utility>

using namespace Qt::Literals::StringLiterals;

namespace chatterino {
namespace {

constexpr int kPersonalLimit = 400;
constexpr int kChannelLimit = 24;
constexpr int kChannelEmoteLimit = 200;
constexpr int kPersonalSaveDelayMs = 20000;

struct Key {
    QString provider;
    QString name;

    bool operator==(const Key &other) const
    {
        return this->provider == other.provider && this->name == other.name;
    }
};

struct KeyHash {
    size_t operator()(const Key &key) const noexcept
    {
        return qHash(key.provider) ^ (qHash(key.name) << 1);
    }
};

QString providerOf(const Emote &emote)
{
    const auto page = QStringView(emote.homePage.string);
    if (page.contains(QLatin1String("betterttv"), Qt::CaseInsensitive))
    {
        return QStringLiteral("BTTV");
    }
    if (page.contains(QLatin1String("frankerfacez"), Qt::CaseInsensitive))
    {
        return QStringLiteral("FFZ");
    }
    if (page.contains(QLatin1String("7tv"), Qt::CaseInsensitive))
    {
        return QStringLiteral("7TV");
    }
    return QStringLiteral("Twitch");
}

QString channelKey(const QString &channelName)
{
    for (const auto ch : channelName)
    {
        if (ch.isSpace() || ch.isUpper())
        {
            return channelName.trimmed().toLower();
        }
    }
    return channelName;
}

bool isOwnMessage(const Message &message)
{
    auto *app = tryGetApp();
    if (app == nullptr)
    {
        return false;
    }
    const auto &userId =
        app->getAccounts()->twitch.getCurrent()->getUserId();
    return !userId.isEmpty() && message.userID == userId;
}

void collect(const MessageElement *element, std::vector<Key> &out)
{
    if (element == nullptr ||
        !element->getFlags().has(MessageElementFlag::Emote))
    {
        return;
    }

    const auto kind = element->type();
    if (kind == EmoteElement::TYPE)
    {
        const auto *emote = static_cast<const EmoteElement *>(element);
        if (emote->getEmote() == nullptr ||
            emote->getEmote()->name.string.isEmpty())
        {
            return;
        }
        out.push_back(
            {providerOf(*emote->getEmote()), emote->getEmote()->name.string});
        return;
    }

    if (kind == LayeredEmoteElement::TYPE)
    {
        const auto *layered =
            static_cast<const LayeredEmoteElement *>(element);
        for (const auto &layer : layered->getEmotes())
        {
            if (layer.ptr == nullptr || layer.ptr->name.string.isEmpty())
            {
                continue;
            }
            out.push_back({providerOf(*layer.ptr), layer.ptr->name.string});
        }
    }
}

QString statsPath()
{
    auto *app = tryGetApp();
    if (app == nullptr)
    {
        return {};
    }
    return app->getPaths().settingsDirectory +
           QStringLiteral("/emote-usage.json");
}

class Store;
Store &store();

class Store
{
public:
    void load()
    {
        if (this->loaded_)
        {
            return;
        }
        this->loaded_ = true;
        this->ensureQuitHook();

        QFile file(statsPath());
        if (!file.open(QIODevice::ReadOnly))
        {
            return;
        }
        const auto document = QJsonDocument::fromJson(file.readAll());
        if (!document.isObject())
        {
            return;
        }
        for (const auto &value : document.object().value("sent").toArray())
        {
            const auto object = value.toObject();
            const auto name = object.value("name").toString();
            const auto provider = object.value("provider").toString();
            const auto count = object.value("count").toInt();
            if (name.isEmpty() || provider.isEmpty() || count <= 0)
            {
                continue;
            }
            this->personal_.insert_or_assign(Key{provider, name}, count);
        }
    }

    void observe(const Channel &channel, const Message &message)
    {
        if (message.flags.has(MessageFlag::System))
        {
            return;
        }

        const bool trackChannel = channel.getType() == Channel::Type::Twitch;
        if (!trackChannel && !isOwnMessage(message))
        {
            return;
        }

        std::vector<Key> keys;
        keys.reserve(4);
        for (const auto &element : message.elements)
        {
            collect(element.get(), keys);
        }
        if (keys.empty())
        {
            return;
        }

        const bool mine = !trackChannel || isOwnMessage(message);

        std::lock_guard lock(this->mutex_);
        this->load();
        if (trackChannel)
        {
            const auto name = channelKey(channel.getName());
            auto &stats = this->channels_[name];
            stats.seen = ++this->channelStamp_;
            for (const auto &key : keys)
            {
                const auto it = stats.counts.find(key);
                if (it != stats.counts.end())
                {
                    it->second += 1;
                }
                else if (static_cast<int>(stats.counts.size()) <
                         kChannelEmoteLimit + 40)
                {
                    stats.counts.emplace(key, 1);
                }
            }
            if (static_cast<int>(stats.counts.size()) > kChannelEmoteLimit + 40)
            {
                this->trimCounts(stats.counts, kChannelEmoteLimit);
            }
            this->dropStaleChannels(name);
        }
        if (mine)
        {
            for (const auto &key : keys)
            {
                this->personal_[key] += 1;
            }
            if (static_cast<int>(this->personal_.size()) > kPersonalLimit + 40)
            {
                this->trimPersonal();
            }
            this->schedulePersonalSave();
        }
    }

    void flushPersonal()
    {
        std::lock_guard lock(this->mutex_);
        this->personalSaveScheduled_ = false;
        if (!this->personalDirty_)
        {
            return;
        }
        this->savePersonal();
    }

    std::vector<EmoteUsageRow> personalRows()
    {
        std::lock_guard lock(this->mutex_);
        this->load();
        return rowsFrom(this->personal_, 80);
    }

    std::vector<EmoteUsageRow> channelRows(const QString &channelName,
                                           int limit)
    {
        std::lock_guard lock(this->mutex_);
        const auto it = this->channels_.constFind(channelKey(channelName));
        if (it == this->channels_.cend())
        {
            return {};
        }
        return rowsFrom(it->counts, limit);
    }

    void resetPersonal()
    {
        std::lock_guard lock(this->mutex_);
        this->loaded_ = true;
        this->personal_.clear();
        this->personalDirty_ = true;
        this->savePersonal();
    }

    void resetChannel(const QString &channelName)
    {
        std::lock_guard lock(this->mutex_);
        this->channels_.remove(channelKey(channelName));
    }

private:
    using Counts = std::unordered_map<Key, int, KeyHash>;

    struct ChannelStats {
        Counts counts;
        quint64 seen = 0;
    };

    static std::vector<EmoteUsageRow> rowsFrom(const Counts &counts, int limit)
    {
        std::vector<EmoteUsageRow> rows;
        rows.reserve(counts.size());
        for (const auto &[key, count] : counts)
        {
            rows.push_back({key.name, key.provider, count});
        }
        std::sort(rows.begin(), rows.end(),
                  [](const EmoteUsageRow &left, const EmoteUsageRow &right) {
                      if (left.count != right.count)
                      {
                          return left.count > right.count;
                      }
                      return left.name.compare(right.name,
                                               Qt::CaseInsensitive) < 0;
                  });
        if (static_cast<int>(rows.size()) > limit)
        {
            rows.resize(static_cast<size_t>(limit));
        }
        return rows;
    }

    void trimCounts(Counts &counts, int limit)
    {
        auto rows = rowsFrom(counts, limit);
        counts.clear();
        for (const auto &row : rows)
        {
            counts.insert_or_assign(Key{row.provider, row.name}, row.count);
        }
    }

    void trimPersonal()
    {
        this->trimCounts(this->personal_, kPersonalLimit);
    }

    void dropStaleChannels(const QString &keep)
    {
        while (this->channels_.size() > kChannelLimit)
        {
            QString oldestKey;
            quint64 oldest = std::numeric_limits<quint64>::max();
            for (auto it = this->channels_.cbegin();
                 it != this->channels_.cend(); ++it)
            {
                if (it.key() == keep)
                {
                    continue;
                }
                if (it->seen < oldest)
                {
                    oldest = it->seen;
                    oldestKey = it.key();
                }
            }
            if (oldestKey.isEmpty())
            {
                return;
            }
            this->channels_.remove(oldestKey);
        }
    }

    void ensureQuitHook()
    {
        static std::atomic<bool> armed{false};
        if (armed.exchange(true))
        {
            return;
        }
        auto *application = QCoreApplication::instance();
        if (application == nullptr)
        {
            armed = false;
            return;
        }
        QObject::connect(application, &QCoreApplication::aboutToQuit,
                         application, [] {
                             store().flushPersonal();
                         });
    }

    void schedulePersonalSave()
    {
        this->personalDirty_ = true;
        if (this->personalSaveScheduled_)
        {
            return;
        }
        this->personalSaveScheduled_ = true;
        auto arm = [] {
            auto *application = QCoreApplication::instance();
            if (application == nullptr)
            {
                return;
            }
            QTimer::singleShot(kPersonalSaveDelayMs, application, [] {
                store().flushPersonal();
            });
        };
        if (isGuiThread())
        {
            arm();
        }
        else
        {
            postToThread(arm);
        }
    }

    void savePersonal()
    {
        this->personalDirty_ = false;
        const auto path = statsPath();
        if (path.isEmpty())
        {
            return;
        }

        QJsonArray sent;
        for (const auto &[key, count] : this->personal_)
        {
            QJsonObject object;
            object.insert("name", key.name);
            object.insert("provider", key.provider);
            object.insert("count", count);
            sent.push_back(object);
        }
        QJsonObject root;
        root.insert("version", 1);
        root.insert("sent", sent);

        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly))
        {
            return;
        }
        const auto data = QJsonDocument(root).toJson(QJsonDocument::Compact);
        if (file.write(data) != data.size() || !file.commit())
        {
            file.cancelWriting();
        }
    }

    std::mutex mutex_;
    bool loaded_ = false;
    bool personalDirty_ = false;
    bool personalSaveScheduled_ = false;
    quint64 channelStamp_ = 0;
    Counts personal_;
    QHash<QString, ChannelStats> channels_;
};

Store &store()
{
    static Store value;
    return value;
}

}  // namespace

EmoteUsageStats &EmoteUsageStats::instance()
{
    static EmoteUsageStats value;
    return value;
}

void EmoteUsageStats::observeMessage(const Channel &channel,
                                     const Message &message)
{
    store().observe(channel, message);
}

std::vector<EmoteUsageRow> EmoteUsageStats::personalRows() const
{
    return store().personalRows();
}

std::vector<EmoteUsageRow> EmoteUsageStats::channelRows(
    const QString &channelName, int limit) const
{
    return store().channelRows(channelName, limit);
}

void EmoteUsageStats::resetPersonal()
{
    store().resetPersonal();
}

void EmoteUsageStats::resetChannel(const QString &channelName)
{
    store().resetChannel(channelName);
}

void fillEmoteStatsMenu(QMenu &menu, const QString &channelName)
{
    const auto channel = channelName.trimmed();
    menu.clear();
    if (channel.isEmpty())
    {
        auto *empty =
            menu.addAction(QStringLiteral("Open a Twitch channel first"));
        empty->setEnabled(false);
        return;
    }
    const auto rows = EmoteUsageStats::instance().channelRows(channel, 12);
    if (rows.empty())
    {
        auto *empty = menu.addAction(
            QStringLiteral("No emotes seen in this channel yet"));
        empty->setEnabled(false);
    }
    else
    {
        for (const auto &row : rows)
        {
            auto *action = menu.addAction(QStringLiteral("%1  %2 (%3)")
                                              .arg(row.count)
                                              .arg(row.name, row.provider));
            action->setEnabled(false);
        }
    }
    menu.addSeparator();
    menu.addAction(QStringLiteral("Reset channel stats"), [channel] {
        EmoteUsageStats::instance().resetChannel(channel);
    });
}

void addEmoteStatsMenu(QMenu &menu, const QString &channelName)
{
    const auto channel = channelName.trimmed();
    auto *stats = menu.addMenu(QStringLiteral("Show emote stats"));
    QObject::connect(stats, &QMenu::aboutToShow, stats, [stats, channel] {
        fillEmoteStatsMenu(*stats, channel);
    });
}

}  // namespace chatterino
