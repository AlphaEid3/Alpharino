// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <QString>
#include <QVector>

#include <functional>
#include <optional>

namespace chatterino {

/// URL and bearer key for the AutoMod Baseline ban service.
/// `key` is a credential: never log this struct, the raw settings file, or
/// the Authorization header built from it.
struct BaselineServiceConfig {
    QString baseUrl;
    QString key;
};

struct BaselineBan {
    QString id;
    QString ts;
    QString channelLogin;
    QString channelId;
    QString userLogin;
    QString userId;
    QString message;
    QString error;
    bool banOk = false;
    bool unbanned = false;
};

struct BaselineBansResponse {
    bool ok = false;
    QString error;
    QVector<BaselineBan> bans;
};

struct BaselineStatusResponse {
    QString line;
};

struct BaselineUnbanResponse {
    bool ok = false;
    QString error;
};

/// Reads baseline-service.json from the settings directory, then the app
/// root directory. `error` receives a message that does not contain the key.
std::optional<BaselineServiceConfig> loadBaselineServiceConfig(QString *error);

void requestBaselineBans(const BaselineServiceConfig &config,
                         std::function<void(BaselineBansResponse)> onDone);

void requestBaselineStatus(const BaselineServiceConfig &config,
                           std::function<void(BaselineStatusResponse)> onDone);

void requestBaselineUnban(const BaselineServiceConfig &config,
                          const QString &banId,
                          std::function<void(BaselineUnbanResponse)> onDone);

}  // namespace chatterino
