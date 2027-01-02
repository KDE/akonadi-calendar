/*
   SPDX-FileCopyrightText: 2026-2027 Laurent Montel <montel@kde.org>

   SPDX-License-Identifier: LGPL-2.0-or-later
*/

#pragma once

#include <QSortFilterProxyModel>
namespace Akonadi
{
class AccountActivitiesAbstract;
class ETMCalendarActivitiesSortFilterProxyModel : public QSortFilterProxyModel
{
    Q_OBJECT
public:
    explicit ETMCalendarActivitiesSortFilterProxyModel(QObject *parent = nullptr);
    ~ETMCalendarActivitiesSortFilterProxyModel() override;
    void setAccountActivities(Akonadi::AccountActivitiesAbstract *accountActivities);

protected:
    [[nodiscard]] bool filterAcceptsRow(int source_row, const QModelIndex &source_parent) const override;

private:
    void slotInvalidateFilter();
    Akonadi::AccountActivitiesAbstract *mAccountActivities = nullptr;
};
}
