// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/alpharino/AlpharinoUpdater.hpp"

#include "Application.hpp"
#include "common/QLogging.hpp"
#include "singletons/Paths.hpp"
#include "singletons/Settings.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QVersionNumber>

#include <utility>

namespace chatterino {

Q_LOGGING_CATEGORY(alpharinoUpdate, "chatterino.alpharino.update")

namespace {

constexpr int kStartupDelayMs = 30 * 1000;
constexpr qint64 kRateLimitMs = 6LL * 60 * 60 * 1000;
constexpr auto kFeedUrl =
    "https://api.github.com/repos/AlphaEid3/Alpharino/releases/latest";

#ifndef ALPHARINO_VERSION
#    define ALPHARINO_VERSION "0.0.0.0"
#endif

QString normalizeSha256(QString value)
{
    value = value.trimmed().toLower();
    if (value.startsWith(QStringLiteral("sha256:")))
    {
        value.remove(0, 7);
    }
    const auto space = value.indexOf(QLatin1Char(' '));
    if (space > 0)
    {
        value.truncate(space);
    }
    return value;
}

bool isSha256Hex(const QString &value)
{
    if (value.size() != 64)
    {
        return false;
    }
    for (const QChar ch : value)
    {
        const auto code = ch.unicode();
        const bool digit = code >= u'0' && code <= u'9';
        const bool hex = code >= u'a' && code <= u'f';
        if (!digit && !hex)
        {
            return false;
        }
    }
    return true;
}

QVersionNumber parseVersion(QString text)
{
    text = text.trimmed();
    if (text.startsWith(QStringLiteral("alpharino-v"), Qt::CaseInsensitive))
    {
        text.remove(0, 11);
    }
    else if (text.startsWith(u'v', Qt::CaseInsensitive))
    {
        text.remove(0, 1);
    }
    return QVersionNumber::fromString(text);
}

bool isNewerVersion(const QString &remote, const QString &local)
{
    const auto remoteVersion = parseVersion(remote);
    const auto localVersion = parseVersion(local);
    if (remoteVersion.isNull() || localVersion.isNull())
    {
        return false;
    }
    return remoteVersion > localVersion;
}

bool isLocalUrl(const QString &url)
{
    return url.startsWith(QStringLiteral("file:"), Qt::CaseInsensitive) ||
           QFileInfo::exists(url);
}

QString localPathFor(const QString &url)
{
    if (url.startsWith(QStringLiteral("file:"), Qt::CaseInsensitive))
    {
        return QUrl(url).toLocalFile();
    }
    return url;
}

QString workDirectory()
{
    const auto root =
        QStandardPaths::writableLocation(QStandardPaths::TempLocation);
    const auto path = QDir(root).filePath(QStringLiteral("alpharino-update"));
    QDir().mkpath(path);
    return path;
}

const char kHelperScript[] = R"ps1(
param(
  [Parameter(Mandatory = $true)][int]$WaitPid,
  [Parameter(Mandatory = $true)][string]$InstallDir,
  [Parameter(Mandatory = $true)][string]$ZipPath,
  [Parameter(Mandatory = $true)][string]$ExePath
)
$ErrorActionPreference = 'Stop'
$log = Join-Path $env:TEMP 'alpharino-update.log'
function Write-Log([string]$Message) {
  Add-Content -LiteralPath $log -Value ((Get-Date -Format o) + ' ' + $Message)
}
function Restore-Backup([string]$Backup, [string]$Dest) {
  if (-not (Test-Path -LiteralPath $Backup)) { return }
  Get-ChildItem -LiteralPath $Backup -Recurse -File | ForEach-Object {
    $rel = $_.FullName.Substring($Backup.Length).TrimStart('\')
    $target = Join-Path $Dest $rel
    $parent = Split-Path -Parent $target
    if ($parent) { New-Item -ItemType Directory -Force -Path $parent | Out-Null }
    Copy-Item -LiteralPath $_.FullName -Destination $target -Force
  }
}
try {
  Write-Log "waiting for $WaitPid"
  $deadline = (Get-Date).AddMinutes(2)
  while (Get-Process -Id $WaitPid -ErrorAction SilentlyContinue) {
    if ((Get-Date) -gt $deadline) { throw "timed out waiting for Alpharino" }
    Start-Sleep -Milliseconds 200
  }
  Start-Sleep -Seconds 1
  $install = (Resolve-Path -LiteralPath $InstallDir).Path.TrimEnd('\')
  $backup = Join-Path $install '.bak-prev'
  if (Test-Path -LiteralPath $backup) {
    Remove-Item -LiteralPath $backup -Recurse -Force
  }
  New-Item -ItemType Directory -Force -Path $backup | Out-Null
  $binaries = Get-ChildItem -LiteralPath $install -Recurse -File | Where-Object {
    $rel = $_.FullName.Substring($install.Length).TrimStart('\')
    $ext = $_.Extension.ToLowerInvariant()
    -not $rel.StartsWith('.bak-prev') -and ($ext -eq '.exe' -or $ext -eq '.dll')
  }
  foreach ($file in $binaries) {
    $rel = $file.FullName.Substring($install.Length).TrimStart('\')
    $dest = Join-Path $backup $rel
    $parent = Split-Path -Parent $dest
    if ($parent) { New-Item -ItemType Directory -Force -Path $parent | Out-Null }
    Copy-Item -LiteralPath $file.FullName -Destination $dest -Force
  }
  $extract = Join-Path $env:TEMP ('alpharino-extract-' + [guid]::NewGuid().ToString('N'))
  Expand-Archive -LiteralPath $ZipPath -DestinationPath $extract -Force
  $root = $extract
  if (Test-Path -LiteralPath (Join-Path $extract 'Alpharino\Alpharino.exe')) {
    $root = Join-Path $extract 'Alpharino'
  } elseif (-not (Test-Path -LiteralPath (Join-Path $extract 'Alpharino.exe'))) {
    $dirs = @(Get-ChildItem -LiteralPath $extract -Directory)
    if ($dirs.Count -eq 1 -and (Test-Path -LiteralPath (Join-Path $dirs[0].FullName 'Alpharino.exe'))) {
      $root = $dirs[0].FullName
    }
  }
  $skip = @{
    'Settings' = $true
    'baseline-service.json' = $true
    '.bak-prev' = $true
    'Logs' = $true
    'Cache' = $true
    'Misc' = $true
    'Themes' = $true
    'Plugins' = $true
    'Crashes' = $true
    'ProfileAvatars' = $true
    'IPC' = $true
    'Dictionaries' = $true
    'modes' = $true
    'portable' = $true
  }
  try {
    Get-ChildItem -LiteralPath $root -Recurse -File | ForEach-Object {
      $rel = $_.FullName.Substring($root.TrimEnd('\').Length).TrimStart('\')
      $top = ($rel -split '\\')[0]
      if ($skip.ContainsKey($top)) { return }
      $dest = Join-Path $install $rel
      $parent = Split-Path -Parent $dest
      if ($parent) { New-Item -ItemType Directory -Force -Path $parent | Out-Null }
      Copy-Item -LiteralPath $_.FullName -Destination $dest -Force
    }
  } catch {
    Write-Log ("copy failed: " + $_.Exception.Message)
    Restore-Backup $backup $install
    throw
  }
  Write-Log "restarting $ExePath"
  $start = New-Object System.Diagnostics.ProcessStartInfo
  $start.FileName = $ExePath
  $start.WorkingDirectory = $install
  $start.UseShellExecute = $false
  foreach ($name in @('ALPHARINO_UPDATE_URL', 'ALPHARINO_CURRENT_VERSION')) {
    if ($start.EnvironmentVariables.ContainsKey($name)) {
      [void]$start.EnvironmentVariables.Remove($name)
    }
  }
  [void][System.Diagnostics.Process]::Start($start)
  Write-Log 'done'
} catch {
  Write-Log $_.Exception.Message
  exit 1
}
)ps1";

}  // namespace

AlpharinoUpdater::AlpharinoUpdater() = default;

AlpharinoUpdater &AlpharinoUpdater::instance()
{
    static auto *instance = new AlpharinoUpdater();
    return *instance;
}

void AlpharinoUpdater::init()
{
    if (this->initialized_)
    {
        return;
    }
    this->initialized_ = true;
    QTimer::singleShot(kStartupDelayMs, this, [this] {
        this->checkForUpdates(false);
    });
}

QString AlpharinoUpdater::currentVersion() const
{
    const auto overrideVersion =
        qEnvironmentVariable("ALPHARINO_CURRENT_VERSION").trimmed();
    if (!overrideVersion.isEmpty())
    {
        return overrideVersion;
    }
    return QStringLiteral(ALPHARINO_VERSION);
}

QString AlpharinoUpdater::feedUrl() const
{
    const auto overrideUrl = qEnvironmentVariable("ALPHARINO_UPDATE_URL").trimmed();
    if (!overrideUrl.isEmpty())
    {
        return overrideUrl;
    }
    return QString::fromLatin1(kFeedUrl);
}

QString AlpharinoUpdater::rateLimitPath() const
{
    if (auto *app = tryGetApp())
    {
        return QDir(app->getPaths().miscDirectory)
            .filePath(QStringLiteral("alpharino-update-check.txt"));
    }
    return {};
}

bool AlpharinoUpdater::automaticChecksEnabled() const
{
    auto *app = tryGetApp();
    if (app == nullptr)
    {
        return false;
    }
    return getSettings()->alpharinoAutomaticUpdates.getValue();
}

bool AlpharinoUpdater::rateLimitBlocksAutomatic() const
{
    const auto path = this->rateLimitPath();
    if (path.isEmpty())
    {
        return false;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
    {
        return false;
    }
    bool ok = false;
    const auto last = file.readAll().trimmed().toLongLong(&ok);
    if (!ok)
    {
        return false;
    }
    return QDateTime::currentMSecsSinceEpoch() - last < kRateLimitMs;
}

void AlpharinoUpdater::rememberCheck() const
{
    const auto path = this->rateLimitPath();
    if (path.isEmpty())
    {
        return;
    }
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
    {
        return;
    }
    file.write(QByteArray::number(QDateTime::currentMSecsSinceEpoch()));
}

void AlpharinoUpdater::setStatus(AlpharinoUpdateStatus status,
                                 const QString &detail)
{
    this->status_ = status;
    if (!detail.isEmpty())
    {
        this->detail_ = detail;
    }
    this->stateChanged.invoke();
}

void AlpharinoUpdater::checkForUpdates(bool userInitiated)
{
    if (this->isBusy())
    {
        return;
    }
    if (!userInitiated)
    {
        if (!this->automaticChecksEnabled() || this->rateLimitBlocksAutomatic())
        {
            return;
        }
    }

    this->announce_ = userInitiated;
    const int generation = ++this->generation_;
    this->setStatus(AlpharinoUpdateStatus::Checking,
                    userInitiated ? QStringLiteral("Checking for Alpharino updates…")
                                  : QString{});

    const auto url = this->feedUrl();
    this->fetchText(
        url, generation,
        [this, generation, userInitiated](const QString &body) {
            if (generation != this->generation_)
            {
                return;
            }
            Release release;
            QString error;
            if (!this->parseRelease(body.toUtf8(), release, error))
            {
                this->rememberCheck();
                if (userInitiated)
                {
                    this->announce_ = true;
                    this->setStatus(AlpharinoUpdateStatus::Error, error);
                }
                else
                {
                    this->announce_ = false;
                    this->setStatus(AlpharinoUpdateStatus::Idle);
                }
                return;
            }
            this->rememberCheck();
            if (!isNewerVersion(release.version, this->currentVersion()))
            {
                this->pending_.reset();
                this->latestVersion_ = release.version;
                this->releaseNotesUrl_ = release.notesUrl;
                this->announce_ = userInitiated;
                this->setStatus(AlpharinoUpdateStatus::UpToDate,
                                QStringLiteral("Alpharino is up to date."));
                return;
            }
            this->pending_ = release;
            this->latestVersion_ = release.version;
            this->releaseNotesUrl_ = release.notesUrl;
            this->announce_ = true;
            this->setStatus(
                AlpharinoUpdateStatus::UpdateAvailable,
                QStringLiteral("Alpharino %1 is available.").arg(release.version));
        },
        [this, generation, userInitiated](const QString &error) {
            if (generation != this->generation_)
            {
                return;
            }
            this->rememberCheck();
            if (userInitiated)
            {
                this->announce_ = true;
                this->setStatus(AlpharinoUpdateStatus::Error, error);
            }
            else
            {
                this->announce_ = false;
                this->setStatus(AlpharinoUpdateStatus::Idle);
            }
            qCWarning(alpharinoUpdate) << "Update check failed:" << error;
        });
}

bool AlpharinoUpdater::parseRelease(const QByteArray &body, Release &release,
                                    QString &error) const
{
    const auto json = QJsonDocument::fromJson(body);
    if (!json.isObject())
    {
        error = QStringLiteral("Alpharino update feed was not valid JSON.");
        return false;
    }
    const auto object = json.object();
    if (object.value(QStringLiteral("message")).isString() &&
        !object.contains(QStringLiteral("tag_name")))
    {
        error = QStringLiteral("No Alpharino release is published yet.");
        return false;
    }
    const bool allowDraft =
        !qEnvironmentVariable("ALPHARINO_UPDATE_URL").trimmed().isEmpty();
    if (!allowDraft &&
        (object.value(QStringLiteral("draft")).toBool() ||
         object.value(QStringLiteral("prerelease")).toBool()))
    {
        error = QStringLiteral("The latest Alpharino release is not public.");
        return false;
    }

    const auto parsed =
        parseVersion(object.value(QStringLiteral("tag_name")).toString());
    if (parsed.isNull())
    {
        error = QStringLiteral("The Alpharino release version was not valid.");
        return false;
    }
    release.version = parsed.toString();
    release.notesUrl = object.value(QStringLiteral("html_url")).toString();
    const auto assets = object.value(QStringLiteral("assets")).toArray();
    for (const auto &value : assets)
    {
        const auto asset = value.toObject();
        const auto name = asset.value(QStringLiteral("name")).toString();
        const auto download =
            asset.value(QStringLiteral("browser_download_url")).toString();
        if (name.compare(QStringLiteral("alpharino-windows-x64-portable.zip"),
                         Qt::CaseInsensitive) == 0)
        {
            release.zipUrl = download;
            const auto digest =
                normalizeSha256(asset.value(QStringLiteral("digest")).toString());
            if (isSha256Hex(digest))
            {
                release.sha256 = digest;
            }
        }
        else if (release.zipUrl.isEmpty() &&
                 name.endsWith(QStringLiteral(".zip"), Qt::CaseInsensitive))
        {
            release.zipUrl = download;
        }
        if (name.endsWith(QStringLiteral(".sha256"), Qt::CaseInsensitive) ||
            name.compare(QStringLiteral("SHA256SUMS"), Qt::CaseInsensitive) ==
                0)
        {
            release.sha256Url = download;
        }
    }
    if (release.version.isEmpty() || release.zipUrl.isEmpty())
    {
        error = QStringLiteral(
            "The Alpharino release has no portable zip.");
        return false;
    }
    if (release.sha256.isEmpty() && release.sha256Url.isEmpty())
    {
        error = QStringLiteral("The Alpharino release has no SHA-256.");
        return false;
    }
    return true;
}

void AlpharinoUpdater::fetchText(
    const QString &url, int generation,
    const std::function<void(const QString &)> &ok,
    const std::function<void(const QString &)> &fail)
{
    if (generation != this->generation_)
    {
        return;
    }
    if (isLocalUrl(url))
    {
        QFile file(localPathFor(url));
        if (!file.open(QIODevice::ReadOnly))
        {
            fail(QStringLiteral("Could not read the update feed."));
            return;
        }
        const auto body = QString::fromUtf8(file.readAll());
        QTimer::singleShot(0, this, [ok, body] {
            ok(body);
        });
        return;
    }

    if (this->network_ == nullptr)
    {
        this->network_ = new QNetworkAccessManager(this);
    }
    QNetworkRequest request{QUrl(url)};
    request.setHeader(QNetworkRequest::UserAgentHeader,
                      QStringLiteral("Alpharino"));
    request.setRawHeader("Accept", "application/vnd.github+json");
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    auto *reply = this->network_->get(request);
    auto *timer = new QTimer(reply);
    timer->setSingleShot(true);
    QObject::connect(timer, &QTimer::timeout, reply, [reply] {
        reply->abort();
    });
    timer->start(60 * 1000);
    QObject::connect(reply, &QNetworkReply::finished, this,
                     [reply, ok, fail] {
                         reply->deleteLater();
                         if (reply->error() != QNetworkReply::NoError)
                         {
                             fail(reply->errorString());
                             return;
                         }
                         ok(QString::fromUtf8(reply->readAll()));
                     });
}

void AlpharinoUpdater::applyUpdate()
{
    if (!this->pending_ || this->isBusy())
    {
        return;
    }
    const int generation = ++this->generation_;
    const auto release = *this->pending_;
    if (isSha256Hex(release.sha256))
    {
        this->downloadZip(release, generation);
        return;
    }
    this->setStatus(AlpharinoUpdateStatus::Downloading, release.version);
    this->fetchText(
        release.sha256Url, generation,
        [this, generation, release](const QString &text) {
            if (generation != this->generation_)
            {
                return;
            }
            auto next = release;
            next.sha256 = normalizeSha256(text);
            if (!isSha256Hex(next.sha256))
            {
                this->setStatus(AlpharinoUpdateStatus::Error,
                                QStringLiteral(
                                    "The Alpharino SHA-256 file was not valid."));
                return;
            }
            this->pending_ = next;
            this->downloadZip(next, generation);
        },
        [this, generation](const QString &error) {
            if (generation != this->generation_)
            {
                return;
            }
            this->setStatus(AlpharinoUpdateStatus::Error, error);
        });
}

void AlpharinoUpdater::downloadZip(const Release &release, int generation)
{
    this->setStatus(AlpharinoUpdateStatus::Downloading,
                    QStringLiteral("Downloading Alpharino %1…")
                        .arg(release.version));
    const auto zipPath =
        QDir(workDirectory())
            .filePath(QStringLiteral("alpharino-windows-x64-portable.zip"));
    const auto expected = release.sha256;
    auto finish = [this, generation, zipPath, expected](bool ok,
                                                        const QString &error) {
            if (generation != this->generation_)
            {
                return;
            }
            if (!ok)
            {
                QFile::remove(zipPath);
                this->setStatus(AlpharinoUpdateStatus::Error, error);
                return;
            }
            QString launchError;
            if (!this->launchHelper(zipPath, launchError))
            {
                this->setStatus(AlpharinoUpdateStatus::Error, launchError);
                return;
            }
            this->setStatus(AlpharinoUpdateStatus::Applying,
                            QStringLiteral(
                                "Restarting to finish the Alpharino update…"));
            QTimer::singleShot(200, this, [] {
                requestApplicationQuit();
            });
        };

    if (isLocalUrl(release.zipUrl))
    {
        QFile input(localPathFor(release.zipUrl));
        QFile output(zipPath);
        if (!input.open(QIODevice::ReadOnly) ||
            !output.open(QIODevice::WriteOnly | QIODevice::Truncate))
        {
            finish(false, QStringLiteral("Could not read the update zip."));
            return;
        }
        QCryptographicHash hash(QCryptographicHash::Sha256);
        while (!input.atEnd())
        {
            const auto chunk = input.read(1024 * 1024);
            hash.addData(chunk);
            if (output.write(chunk) != chunk.size())
            {
                finish(false, QStringLiteral("Could not save the update zip."));
                return;
            }
        }
        const auto actual = QString::fromLatin1(hash.result().toHex());
        if (actual.compare(expected, Qt::CaseInsensitive) != 0)
        {
            finish(false, QStringLiteral(
                              "The download did not match its SHA-256."));
            return;
        }
        QTimer::singleShot(0, this, [finish] {
            finish(true, {});
        });
        return;
    }

    if (this->network_ == nullptr)
    {
        this->network_ = new QNetworkAccessManager(this);
    }
    auto *output = new QFile(zipPath, this);
    if (!output->open(QIODevice::WriteOnly | QIODevice::Truncate))
    {
        output->deleteLater();
        finish(false, QStringLiteral("Could not save the update zip."));
        return;
    }
    auto *hash = new QCryptographicHash(QCryptographicHash::Sha256);
    QNetworkRequest request{QUrl(release.zipUrl)};
    request.setHeader(QNetworkRequest::UserAgentHeader,
                      QStringLiteral("Alpharino"));
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    auto *reply = this->network_->get(request);
    QObject::connect(reply, &QNetworkReply::readyRead, this,
                     [reply, output, hash] {
                         const auto chunk = reply->readAll();
                         hash->addData(chunk);
                         output->write(chunk);
                     });
    QObject::connect(
        reply, &QNetworkReply::finished, this,
        [this, reply, output, hash, finish, expected] {
            reply->deleteLater();
            output->close();
            output->deleteLater();
            const auto actual = QString::fromLatin1(hash->result().toHex());
            delete hash;
            if (reply->error() != QNetworkReply::NoError)
            {
                finish(false, reply->errorString());
                return;
            }
            if (actual.compare(expected, Qt::CaseInsensitive) != 0)
            {
                finish(false, QStringLiteral(
                                  "The download did not match its SHA-256."));
                return;
            }
            finish(true, {});
        });
}

bool AlpharinoUpdater::launchHelper(const QString &zipPath,
                                    QString &error) const
{
    const auto scriptPath =
        QDir(workDirectory()).filePath(QStringLiteral("apply.ps1"));
    QFile script(scriptPath);
    if (!script.open(QIODevice::WriteOnly | QIODevice::Truncate))
    {
        error = QStringLiteral("Could not write the updater script.");
        return false;
    }
    script.write(kHelperScript);
    script.close();

    QStringList args{
        QStringLiteral("-NoProfile"),
        QStringLiteral("-ExecutionPolicy"),
        QStringLiteral("Bypass"),
        QStringLiteral("-WindowStyle"),
        QStringLiteral("Hidden"),
        QStringLiteral("-File"),
        scriptPath,
        QStringLiteral("-WaitPid"),
        QString::number(QCoreApplication::applicationPid()),
        QStringLiteral("-InstallDir"),
        QCoreApplication::applicationDirPath(),
        QStringLiteral("-ZipPath"),
        zipPath,
        QStringLiteral("-ExePath"),
        QCoreApplication::applicationFilePath(),
    };
    if (!QProcess::startDetached(QStringLiteral("powershell.exe"), args))
    {
        error = QStringLiteral("Could not start the Alpharino updater.");
        return false;
    }
    return true;
}

AlpharinoUpdateStatus AlpharinoUpdater::status() const
{
    return this->status_;
}

QString AlpharinoUpdater::statusText() const
{
    return this->detail_;
}

QString AlpharinoUpdater::latestVersion() const
{
    return this->latestVersion_;
}

QString AlpharinoUpdater::releaseNotesUrl() const
{
    return this->releaseNotesUrl_;
}

bool AlpharinoUpdater::shouldShowUpdateButton() const
{
    switch (this->status_)
    {
        case AlpharinoUpdateStatus::UpdateAvailable:
        case AlpharinoUpdateStatus::Downloading:
        case AlpharinoUpdateStatus::Applying:
        case AlpharinoUpdateStatus::Error:
            return true;
        default:
            return false;
    }
}

bool AlpharinoUpdater::shouldShowNotice() const
{
    switch (this->status_)
    {
        case AlpharinoUpdateStatus::UpdateAvailable:
        case AlpharinoUpdateStatus::Downloading:
        case AlpharinoUpdateStatus::Applying:
            return true;
        case AlpharinoUpdateStatus::Checking:
        case AlpharinoUpdateStatus::UpToDate:
        case AlpharinoUpdateStatus::Error:
            return this->announce_;
        default:
            return false;
    }
}

bool AlpharinoUpdater::isBusy() const
{
    return this->status_ == AlpharinoUpdateStatus::Checking ||
           this->status_ == AlpharinoUpdateStatus::Downloading ||
           this->status_ == AlpharinoUpdateStatus::Applying;
}

bool AlpharinoUpdater::isError() const
{
    return this->status_ == AlpharinoUpdateStatus::Error;
}

AlpharinoUpdater *getAlpharinoUpdater()
{
    return &AlpharinoUpdater::instance();
}

}  // namespace chatterino
