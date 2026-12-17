// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "providers/baseline/BaselineClient.hpp"
#include "widgets/BasePopup.hpp"

#include <QPoint>
#include <QPointer>
#include <QSet>
#include <QString>

#include <atomic>
#include <memory>

class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QShowEvent;
class QTableWidget;
class QTimer;

namespace chatterino {

class BaselineBansPopup final : public BasePopup
{
public:
    static void showPopup(QWidget *parent = nullptr);

    ~BaselineBansPopup() override;

protected:
    void themeChangedEvent() override;
    void showEvent(QShowEvent *event) override;

private:
    explicit BaselineBansPopup(QWidget *parent);

    void refresh();
    void applyBans(BaselineBansResponse response);
    void rebuildTable();
    void syncChannelFilter();
    void applyFilters();
    void updateStatusLabel();
    void confirmUnban(const QString &id);
    void markUnbanned(const QString &id);
    void setUnbanPending(const QString &id, bool pending);
    void copyBan(const QString &id);
    void showCopyMenu(const QPoint &globalPos, const QString &id);
    const BaselineBan *banById(const QString &id) const;
    void applyTheme();

    QLabel *statusLabel_ = nullptr;
    QLineEdit *filterEdit_ = nullptr;
    QComboBox *channelFilter_ = nullptr;
    QPushButton *refreshButton_ = nullptr;
    QTableWidget *table_ = nullptr;
    QTimer *refreshTimer_ = nullptr;
    QTimer *rowResizeTimer_ = nullptr;

    QVector<BaselineBan> bans_;
    QString statusLine_;
    QString bansError_;
    QString actionError_;
    QSet<QString> unbannedIds_;
    QSet<QString> pendingUnbans_;
    int refreshGeneration_ = 0;
    bool positioned_ = false;
    std::shared_ptr<std::atomic<bool>> alive_;

    static QPointer<BaselineBansPopup> openPopup_;
};

}  // namespace chatterino
