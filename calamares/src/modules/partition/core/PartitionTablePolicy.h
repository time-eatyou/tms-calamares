/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PARTITION_TABLE_POLICY_H
#define PARTITION_TABLE_POLICY_H

#include <kpmcore/core/partitiontable.h>

#include <QString>

namespace PartitionTablePolicy
{

enum class FirmwareMode
{
    Unknown,
    Bios,
    Uefi,
    Hybrid
};

struct Decision
{
    bool valid = false;
    PartitionTable::TableType tableType = PartitionTable::unknownTableType;
    bool needsBiosBoot = false;
    bool needsEfiSystemPartition = false;
    QString error;
};

/**
 * Decide the table and boot partitions for a new automatic layout.
 *
 * @p configuredType may be unknownTableType when the configuration leaves the
 * choice to Calamares.  The capacity is deliberately checked against the
 * logical sector geometry so a failed or inconsistent probe cannot silently
 * select MBR.
 */
Decision decide( qint64 capacityBytes,
                 qint64 totalLogicalSectors,
                 qint64 logicalSectorSize,
                 FirmwareMode firmware,
                 PartitionTable::TableType configuredType = PartitionTable::unknownTableType );

}  // namespace PartitionTablePolicy

#endif  // PARTITION_TABLE_POLICY_H
