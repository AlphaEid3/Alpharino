// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <QElapsedTimer>
#include <QFile>
#include <QString>
#include <QtGlobal>

#include <mutex>

namespace chatterino {

/// Appends one line to ALPHARINO_STARTUP_LOG. No-op when that variable is unset.
inline void noteStartupEvent(const QString &event)
{
    const QByteArray path = qgetenv("ALPHARINO_STARTUP_LOG");
    if (path.isEmpty() || path == "0")
    {
        return;
    }

    static QElapsedTimer timer = [] {
        QElapsedTimer started;
        started.start();
        return started;
    }();
    static std::mutex mutex;

    const std::lock_guard<std::mutex> lock(mutex);
    QFile file(QString::fromLocal8Bit(path));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Append))
    {
        return;
    }
    const auto line = QString::number(timer.elapsed()) + QLatin1Char(' ') +
                      event + QLatin1Char('\n');
    file.write(line.toUtf8());
}

}  // namespace chatterino
