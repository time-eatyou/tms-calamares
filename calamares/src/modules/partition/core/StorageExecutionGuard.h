/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PARTITION_STORAGE_EXECUTION_GUARD_H
#define PARTITION_STORAGE_EXECUTION_GUARD_H

#include <QString>

#include <QtGlobal>

class Device;

namespace PartitionStorage
{

struct ExecutionIdentity
{
    QString deviceNode;
    qint64 capacity = -1;
    qint64 logicalSectors = -1;
    qint64 logicalSectorSize = -1;
};

ExecutionIdentity captureExecutionIdentity( const Device* device );
bool matchesExecutionIdentity( const Device* device, const ExecutionIdentity& expected, QString* reason = nullptr );
bool probeBlockState( const QString& deviceNode, const QString& phase, QString* details = nullptr );

}  // namespace PartitionStorage

#endif  // PARTITION_STORAGE_EXECUTION_GUARD_H
