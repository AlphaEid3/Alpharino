// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <pajlada/signals/signal.hpp>
#include <QObject>
#include <QString>

#include <functional>
#include <optional>

class QNetworkAccessManager;

namespace chatterino {

enum class AlpharinoUpdateStatus {
    Idle,
    Checking,
    UpToDate,
    UpdateAvailable,
    Downloading,
    Applying,
    Error,
};

class AlpharinoUpdater final : public QObject
{
    Q_OBJECT

public:
    static AlpharinoUpdater &instance();

    void init();
    void checkForUpdates(bool userInitiated);
    void applyUpdate();

    AlpharinoUpdateStatus status() const;
    QString statusText() const;
    QString latestVersion() const;
    QString releaseNotesUrl() const;
    bool shouldShowUpdateButton() const;
    bool shouldShowNotice() const;
    bool isBusy() const;
    bool isError() const;

    pajlada::Signals::NoArgSignal stateChanged;

private:
    struct Release {
        QString version;
        QString notesUrl;
        QString zipUrl;
        QString sha256Url;
        QString sha256;
    };

    AlpharinoUpdater();

    void setStatus(AlpharinoUpdateStatus status, const QString &detail = {});
    QString currentVersion() const;
    QString feedUrl() const;
    QString rateLimitPath() const;
    bool automaticChecksEnabled() const;
    bool rateLimitBlocksAutomatic() const;
    void rememberCheck() const;

    void fetchText(const QString &url, int generation,
                   const std::function<void(const QString &)> &ok,
                   const std::function<void(const QString &)> &fail);
    void downloadZip(const Release &release, int generation);

    bool parseRelease(const QByteArray &body, Release &release,
                      QString &error) const;
    bool launchHelper(const QString &zipPath, QString &error) const;

    AlpharinoUpdateStatus status_{AlpharinoUpdateStatus::Idle};
    QString detail_;
    QString latestVersion_;
    QString releaseNotesUrl_;
    bool initialized_{};
    bool announce_{};
    int generation_{};
    std::optional<Release> pending_;
    QNetworkAccessManager *network_{};
};

AlpharinoUpdater *getAlpharinoUpdater();

}  // namespace chatterino
