// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/translation/HoverTranslate.hpp"

#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "providers/translation/Translator.hpp"
#include "util/PostToThread.hpp"

#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

#include <optional>

namespace chatterino {
namespace {

constexpr int kMinGapMs = 350;
constexpr int kTimeoutMs = 8000;
constexpr int kMaxChars = 500;

struct Pending {
    QString key;
    QString text;
    std::function<void(HoverTranslation)> done;
};

struct State {
    QHash<QString, HoverTranslation> cache;
    std::optional<Pending> queued;
    bool busy = false;
    qint64 lastStartMs = 0;
};

State &state()
{
    static State value;
    return value;
}

QString clip(QString text)
{
    text = trimTextForTranslation(text);
    if (text.size() > kMaxChars)
    {
        text = text.left(kMaxChars);
    }
    return text;
}

QString languageLabel(QString code)
{
    code = code.trimmed().toLower();
    const auto dash = code.indexOf(QLatin1Char('-'));
    if (dash > 0)
    {
        code = code.left(dash);
    }
    const auto name = translationLanguageName(code);
    return name.isEmpty() ? code.toUpper() : name;
}

void pump();

void deliver(const Pending &pending, const HoverTranslation &result)
{
    state().cache.insert(pending.key, result);
    if (pending.done)
    {
        pending.done(result);
    }
    state().busy = false;
    pump();
}

void fetchMyMemory(Pending pending)
{
    QUrl url(QStringLiteral("https://api.mymemory.translated.net/get"));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("q"), pending.text);
    query.addQueryItem(QStringLiteral("langpair"),
                       QStringLiteral("Autodetect|en"));
    url.setQuery(query);

    NetworkRequest(url)
        .timeout(kTimeoutMs)
        .header("User-Agent", "Alpharino")
        .concurrent()
        .onSuccess([pending](const NetworkResult &result) {
            const auto json =
                QJsonDocument::fromJson(result.getData()).object();
            const auto data =
                json.value(QStringLiteral("responseData")).toObject();
            auto english = data.value(QStringLiteral("translatedText"))
                               .toString()
                               .trimmed();
            const auto detected =
                data.value(QStringLiteral("detectedLanguage")).toString();
            const auto status =
                json.value(QStringLiteral("responseStatus")).toInt();
            runInGuiThread([pending, english = std::move(english), detected,
                            status]() mutable {
                if (status != 200 || english.isEmpty() ||
                    english.contains(QStringLiteral("MYMEMORY WARNING")))
                {
                    HoverTranslation failed;
                    failed.unavailable = true;
                    deliver(pending, failed);
                    return;
                }
                HoverTranslation ok;
                ok.english = english;
                ok.language = languageLabel(detected);
                ok.englishSource =
                    detected.trimmed().toLower() == QStringLiteral("en");
                deliver(pending, ok);
            });
        })
        .onError([pending](const NetworkResult &) {
            runInGuiThread([pending] {
                HoverTranslation failed;
                failed.unavailable = true;
                deliver(pending, failed);
            });
        })
        .execute();
}

void fetchGoogle(Pending pending)
{
    QUrl url(
        QStringLiteral("https://translate.googleapis.com/translate_a/single"));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("client"), QStringLiteral("gtx"));
    query.addQueryItem(QStringLiteral("sl"), QStringLiteral("auto"));
    query.addQueryItem(QStringLiteral("tl"), QStringLiteral("en"));
    query.addQueryItem(QStringLiteral("dt"), QStringLiteral("t"));
    query.addQueryItem(QStringLiteral("dj"), QStringLiteral("1"));
    query.addQueryItem(QStringLiteral("q"), pending.text);
    url.setQuery(query);

    NetworkRequest(url)
        .timeout(kTimeoutMs)
        .header("User-Agent", "Alpharino")
        .concurrent()
        .onSuccess([pending](const NetworkResult &result) {
            const auto json =
                QJsonDocument::fromJson(result.getData()).object();
            QString english;
            for (const auto &sentence :
                 json.value(QStringLiteral("sentences")).toArray())
            {
                english += sentence.toObject()
                               .value(QStringLiteral("trans"))
                               .toString();
            }
            english = english.trimmed();
            const auto src = json.value(QStringLiteral("src")).toString();
            runInGuiThread(
                [pending, english = std::move(english), src]() mutable {
                    if (english.isEmpty() || src.isEmpty())
                    {
                        fetchMyMemory(pending);
                        return;
                    }
                    HoverTranslation ok;
                    ok.english = english;
                    ok.language = languageLabel(src);
                    ok.englishSource =
                        src.trimmed().compare(QStringLiteral("en"),
                                              Qt::CaseInsensitive) == 0;
                    deliver(pending, ok);
                });
        })
        .onError([pending](const NetworkResult &) {
            runInGuiThread([pending] {
                fetchMyMemory(pending);
            });
        })
        .execute();
}

void start(Pending pending)
{
    auto &slot = state();
    slot.busy = true;
    slot.lastStartMs = QDateTime::currentMSecsSinceEpoch();
    // Google first. fetchGoogle calls fetchMyMemory when Google fails.
    fetchGoogle(std::move(pending));
}

void pump()
{
    auto &slot = state();
    if (slot.busy || !slot.queued)
    {
        return;
    }
    const auto wait =
        kMinGapMs - int(QDateTime::currentMSecsSinceEpoch() - slot.lastStartMs);
    if (wait > 0)
    {
        QTimer::singleShot(wait, [] {
            pump();
        });
        return;
    }
    auto pending = std::move(*slot.queued);
    slot.queued.reset();
    if (const auto it = slot.cache.constFind(pending.key);
        it != slot.cache.cend())
    {
        if (pending.done)
        {
            pending.done(*it);
        }
        pump();
        return;
    }
    start(std::move(pending));
}

}  // namespace

bool hoverTranslateWorthAsking(const QString &text)
{
    static const QRegularExpression url(
        QStringLiteral(R"((https?://|www\.)\S+)"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression mention(QStringLiteral(R"(@\w+)"));
    auto stripped = text;
    stripped.remove(url);
    stripped.remove(mention);

    int letters = 0;
    bool nonLatin = false;
    for (const auto &ch : stripped)
    {
        if (!ch.isLetter())
        {
            continue;
        }
        ++letters;
        const auto script = ch.script();
        if (script != QChar::Script_Latin && script != QChar::Script_Common &&
            script != QChar::Script_Inherited)
        {
            nonLatin = true;
        }
    }
    return letters >= (nonLatin ? 3 : 8);
}

std::optional<HoverTranslation> cachedHoverTranslation(const QString &cacheKey)
{
    const auto key = cacheKey;
    if (key.isEmpty())
    {
        return std::nullopt;
    }
    const auto it = state().cache.constFind(key);
    if (it == state().cache.cend())
    {
        return std::nullopt;
    }
    return *it;
}

void requestHoverTranslation(const QString &cacheKey, const QString &text,
                             std::function<void(HoverTranslation)> done)
{
    const auto key = cacheKey.isEmpty() ? text : cacheKey;
    const auto body = clip(text);
    if (key.isEmpty() || body.isEmpty())
    {
        HoverTranslation failed;
        failed.unavailable = true;
        if (done)
        {
            done(failed);
        }
        return;
    }

    auto &slot = state();
    if (const auto it = slot.cache.constFind(key); it != slot.cache.cend())
    {
        if (done)
        {
            done(*it);
        }
        return;
    }

    slot.queued = Pending{key, body, std::move(done)};
    pump();
}

}  // namespace chatterino
