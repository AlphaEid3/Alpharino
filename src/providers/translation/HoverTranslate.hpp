// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <QString>

#include <functional>
#include <optional>

namespace chatterino {

struct HoverTranslation {
    /// English name when we know it, otherwise the language code.
    QString language;
    QString english;
    /// The detector said the message was already English.
    bool englishSource = false;
    /// Both sources failed. The tooltip should say "Translation unavailable".
    bool unavailable = false;
};

/// Cheap skip for emote dumps, links, mentions, and very short text.
/// A non-Latin script can be shorter and still be worth a lookup.
bool hoverTranslateWorthAsking(const QString &text);

/// Session cache lookup. Empty when this message has not been requested yet.
std::optional<HoverTranslation> cachedHoverTranslation(const QString &cacheKey);

/// Session cache, keyed by the caller (message id, or the text when there is
/// no id). Runs off the GUI thread and delivers `done` back on it.
/// Google's keyless endpoint is tried first. MyMemory is the fallback.
/// Swap that order in HoverTranslate.cpp if one of them stops answering.
void requestHoverTranslation(const QString &cacheKey, const QString &text,
                             std::function<void(HoverTranslation)> done);

}  // namespace chatterino
