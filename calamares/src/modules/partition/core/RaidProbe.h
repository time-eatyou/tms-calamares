/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PARTITION_RAID_PROBE_H
#define PARTITION_RAID_PROBE_H

#include <QList>
#include <QString>
#include <QStringList>
#include <QVariantList>

namespace PartitionRaid
{

enum class ArrayState
{
    Unknown,
    Active,
    Degraded,
    Resync,
    Recovery,
    Reshape,
    Inactive
};

struct ArrayInfo
{
    QString devicePath;
    QString uuid;
    QString name;
    QString level;
    QString metadata;
    QString stateText;
    QStringList members;
    int activeDevices = -1;
    int expectedDevices = -1;
    ArrayState state = ArrayState::Unknown;
    bool supportedNativeRaid1 = false;
    bool identityConflict = false;
    bool readOnlyAssemblyCandidate = false;
    QString supportReason;
    QString assemblyReason;
};

QList< ArrayInfo > parseMdstat( const QString& contents );
QList< ArrayInfo > parseMdadmScan( const QString& contents );
QList< ArrayInfo > mergeSnapshots( const QList< ArrayInfo >& status, const QList< ArrayInfo >& metadata );
QVariantList toVariantList( const QList< ArrayInfo >& arrays );

bool isReadOnlyAssemblyCandidate( const ArrayInfo& array, QString* reason = nullptr );
bool isSnapshotMember( const QVariantList& snapshot, const QString& devicePath );

QString stateName( ArrayState state );

}  // namespace PartitionRaid

#endif  // PARTITION_RAID_PROBE_H
