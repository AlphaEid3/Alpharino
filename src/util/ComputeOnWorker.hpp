// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "util/PostToThread.hpp"

#include <QThreadPool>

#include <memory>
#include <utility>

namespace chatterino {

/// Runs `work` on the global thread pool, then `apply` on the GUI thread.
/// `work` must not touch widgets. Both functors are kept alive until `apply`
/// has run.
template <typename Work, typename Apply>
void computeOnWorker(Work work, Apply apply)
{
    auto state = std::make_shared<std::pair<Work, Apply>>(std::move(work),
                                                          std::move(apply));
    auto *pool = QThreadPool::globalInstance();
    if (pool == nullptr)
    {
        return;
    }

    pool->start([state] {
        using Result = decltype(state->first());
        auto result = std::make_shared<Result>(state->first());
        runInGuiThread([state, result] {
            state->second(std::move(*result));
        });
    });
}

}  // namespace chatterino
