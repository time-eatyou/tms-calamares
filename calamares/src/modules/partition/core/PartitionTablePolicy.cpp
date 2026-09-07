/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "PartitionTablePolicy.h"

#include <QtGlobal>

#include <limits>

namespace
{
constexpr qint64 twoTiB = 2LL * 1024LL * 1024LL * 1024LL * 1024LL;

PartitionTablePolicy::Decision
invalid( const QString& message )
{
    PartitionTablePolicy::Decision result;
    result.error = message;
    return result;
}
}  // namespace

namespace PartitionTablePolicy
{

Decision
decide( qint64 capacityBytes,
         qint64 totalLogicalSectors,
         qint64 logicalSectorSize,
         FirmwareMode firmware,
         PartitionTable::TableType configuredType )
{
    if ( capacityBytes <= 0 || totalLogicalSectors <= 0 || logicalSectorSize <= 0 )
    {
        return invalid( QStringLiteral( "The disk capacity or logical-sector geometry is invalid." ) );
    }

    if ( totalLogicalSectors > std::numeric_limits< qint64 >::max() / logicalSectorSize )
    {
        return invalid( QStringLiteral( "The disk logical-sector geometry overflows the supported range." ) );
    }

    const qint64 calculatedCapacity = totalLogicalSectors * logicalSectorSize;
    if ( calculatedCapacity != capacityBytes )
    {
        return invalid( QStringLiteral( "The disk capacity does not match its logical-sector geometry." ) );
    }

    if ( firmware == FirmwareMode::Unknown )
    {
        return invalid( QStringLiteral( "The firmware boot mode is unknown; automatic partitioning is disabled." ) );
    }

    const bool largeForMbrPolicy = capacityBytes >= twoTiB;
    const PartitionTable::TableType automaticType
        = ( firmware == FirmwareMode::Uefi || firmware == FirmwareMode::Hybrid || largeForMbrPolicy )
        ? PartitionTable::gpt
        : PartitionTable::msdos;

    const PartitionTable::TableType tableType
        = configuredType == PartitionTable::unknownTableType ? automaticType : configuredType;

    if ( tableType != PartitionTable::gpt && tableType != PartitionTable::msdos )
    {
        return invalid( QStringLiteral( "The requested partition-table type is not supported for a new layout." ) );
    }

    if ( tableType == PartitionTable::msdos
         && ( largeForMbrPolicy || firmware == FirmwareMode::Uefi || firmware == FirmwareMode::Hybrid ) )
    {
        return invalid( QStringLiteral( "This firmware and disk size require GPT; MBR is not allowed." ) );
    }

    Decision result;
    result.valid = true;
    result.tableType = tableType;
    result.needsBiosBoot = tableType == PartitionTable::gpt
        && ( firmware == FirmwareMode::Bios || firmware == FirmwareMode::Hybrid );
    result.needsEfiSystemPartition = tableType == PartitionTable::gpt
        && ( firmware == FirmwareMode::Uefi || firmware == FirmwareMode::Hybrid );
    return result;
}

}  // namespace PartitionTablePolicy
