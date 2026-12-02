/*
   SPDX-FileCopyrightText: 2026 Laurent Montel <montel@kde.org>

   SPDX-License-Identifier: LGPL-2.0-or-later
*/
#include "etmcalendaractivitiessortfilterproxymodel.h"
#include <Akonadi/AccountActivitiesAbstract>
#include <Akonadi/AgentManager>
#include <Akonadi/EntityTreeModel>
using namespace Akonadi;

ETMCalendarActivitiesSortFilterProxyModel::ETMCalendarActivitiesSortFilterProxyModel(QObject *parent)
    : QSortFilterProxyModel(parent)
{
    connect(Akonadi::AgentManager::self(), &Akonadi::AgentManager::instanceActivitiesChanged, this, [this]() {
        if (mAccountActivities) {
            slotInvalidateFilter();
        }
    });
}

ETMCalendarActivitiesSortFilterProxyModel::~ETMCalendarActivitiesSortFilterProxyModel() = default;

void ETMCalendarActivitiesSortFilterProxyModel::setAccountActivities(Akonadi::AccountActivitiesAbstract *accountActivities)
{
    if (mAccountActivities) {
        disconnect(mAccountActivities,
                   &Akonadi::AccountActivitiesAbstract::activitiesChanged,
                   this,
                   &ETMCalendarActivitiesSortFilterProxyModel::slotInvalidateFilter);
    }
    mAccountActivities = accountActivities;
    if (mAccountActivities) {
        connect(mAccountActivities,
                &Akonadi::AccountActivitiesAbstract::activitiesChanged,
                this,
                &ETMCalendarActivitiesSortFilterProxyModel::slotInvalidateFilter);
    }
}

void ETMCalendarActivitiesSortFilterProxyModel::slotInvalidateFilter()
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    beginFilterChange();
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
#else
    invalidateFilter();
#endif
}

bool ETMCalendarActivitiesSortFilterProxyModel::filterAcceptsRow(int source_row, const QModelIndex &source_parent) const
{
    if (mAccountActivities) {
        const QModelIndex idx = sourceModel()->index(source_row, 0, source_parent);
        auto col = idx.data(Akonadi::EntityTreeModel::CollectionRole).value<Akonadi::Collection>();
        if (!col.isValid()) {
            col = idx.data(Akonadi::EntityTreeModel::ParentCollectionRole).value<Akonadi::Collection>();
        }
        const Akonadi::AgentInstance instance = Akonadi::AgentManager::self()->instance(col.resource());
        return !instance.activitiesEnabled() || mAccountActivities->filterAcceptsRow(instance.activities());
    }
    return true;
}

#include "moc_etmcalendaractivitiessortfilterproxymodel.cpp"
