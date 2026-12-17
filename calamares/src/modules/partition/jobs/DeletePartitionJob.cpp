/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-FileCopyrightText: 2014 Aurélien Gâteau <agateau@kde.org>
 *   SPDX-FileCopyrightText: 2015 Teo Mrnjavac <teo@kde.org>
 *   SPDX-FileCopyrightText: 2017 Adriaan de Groot <groot@kde.org>
 *   SPDX-License-Identifier: GPL-3.0-or-later
 *
 *   Calamares is Free Software: see the License-Identifier above.
 *
 */

#include "DeletePartitionJob.h"

#include "core/PartedBackend.h"
#include "core/PartitionTool.h"

#include "core/KPMHelpers.h"
#include "core/StorageExecutionGuard.h"

#include "partition/Sync.h"
#include "utils/Logger.h"
#include "utils/System.h"

#include <kpmcore/core/device.h>
#include <kpmcore/core/partition.h>
#include <kpmcore/core/partitiontable.h>
#include <kpmcore/fs/filesystem.h>
#include <kpmcore/ops/deleteoperation.h>
#include <kpmcore/util/report.h>

#include <QCoreApplication>

/** @brief Determine if the given partition is of type Zfs
 *
 * Returns true if @p partition is of type Zfs
 *
 */
static bool
isZfs( Partition* partition )
{
    return partition->fileSystem().type() == FileSystem::Type::Zfs;
}

/** @brief Remove the given partition manually
 *
 * Uses sfdisk to remove @p partition.  This should only be used in cases
 * where using kpmcore to remove the partition would not be appropriate
 *
 */
static Calamares::JobResult
removePartition( Device* device, Partition* partition )
{
    const auto expected = PartitionStorage::captureExecutionIdentity( device );
    QString probeError;
    if ( !PartitionStorage::validatePlannedDevice( expected.deviceNode, &probeError )
         || !PartitionStorage::verifyUnused( { expected.deviceNode, partition->partitionPath() }, &probeError ) )
    {
        return Calamares::JobResult::error(
            QCoreApplication::translate( DeletePartitionJob::staticMetaObject.className(), "Cannot verify the target disk" ),
            probeError );
    }

    const QStringList command { "sfdisk", "--delete", "--force", partition->devicePath(),
                                QString::number( partition->number() ) };
    cDebug() << "ZFS sfdisk command:" << Logger::RedactedCommand( command );
    auto r = Calamares::System::instance()->runCommand( command, std::chrono::seconds( 5 ) );
    cDebug() << "ZFS sfdisk result: exit" << r.getExitCode() << "output:" << Logger::NoQuote << r.getOutput();
    if ( r.getExitCode() != 0 || r.getOutput().contains( "failed" ) )
    {
        return Calamares::JobResult::error(
            QCoreApplication::translate( DeletePartitionJob::staticMetaObject.className(), "Deletion Failed" ),
            QCoreApplication::translate( DeletePartitionJob::staticMetaObject.className(),
                                         "Failed to delete the partition with output: " )
                + r.getOutput() );
    }
    else
    {
        Calamares::Partition::sync();
        if ( !PartitionStorage::probeBlockState( expected.deviceNode, QStringLiteral( "after ZFS sfdisk delete" ), &probeError )
             || !PartitionStorage::matchesExecutionIdentity( device, expected, &probeError ) )
        {
            return Calamares::JobResult::error(
                QCoreApplication::translate( DeletePartitionJob::staticMetaObject.className(), "Cannot verify the target disk" ),
                QCoreApplication::translate( DeletePartitionJob::staticMetaObject.className(),
                                             "sfdisk reported a write, but the target disk could not be verified. "
                                             "The operation will not be retried. " )
                    + probeError );
        }
        if ( !PartitionStorage::verifyRemovedRange( expected.deviceNode, partition->firstSector(), partition->length(), &probeError )
             || !PartitionStorage::acceptVerifiedState( expected.deviceNode, &probeError ) )
        {
            return Calamares::JobResult::error( QStringLiteral( "Cannot verify the deleted partition" ), probeError );
        }
        return Calamares::JobResult::ok();
    }
}

DeletePartitionJob::DeletePartitionJob( Device* device, Partition* partition )
    : PartitionJob( partition )
    , m_device( device )
{
}

QString
DeletePartitionJob::prettyName() const
{
    return tr( "Deleting partition %1…", "@status" ).arg( m_partition->partitionPath() );
}

QString
DeletePartitionJob::prettyDescription() const
{
    return tr( "Deleting partition <strong>%1</strong>…", "@status" ).arg( m_partition->partitionPath() );
}

QString
DeletePartitionJob::prettyStatusMessage() const
{
    return tr( "Deleting partition %1…", "@status" ).arg( m_partition->partitionPath() );
}

Calamares::JobResult
DeletePartitionJob::exec()
{
    if ( PartitionTool::isPartedSelected() )
    {
        return PartedBackend::deletePartition( m_device, m_partition );
    }

    // The current implementation of remove() for zfs in kpmcore trys to destroy the zpool by label
    // This isn't what we want here so we delete the partition instead.
    if ( isZfs( m_partition ) )
    {
        return removePartition( m_device, m_partition );
    }

    return KPMHelpers::execute( DeleteOperation( *m_device, m_partition ),
                                tr( "The installer failed to delete partition %1." ).arg( m_partition->devicePath() ),
                                m_device, m_partition );
}

void
DeletePartitionJob::updatePreview()
{
    m_partition->parent()->remove( m_partition );
    m_device->partitionTable()->updateUnallocated( *m_device );

    // Copied from PM DeleteOperation::checkAdjustLogicalNumbers():
    //
    // If the deleted partition is a logical one, we need to adjust the numbers
    // of the other logical partitions in the extended one, if there are any,
    // because the OS will do that, too: Logicals must be numbered without gaps,
    // i.e., a numbering like sda5, sda6, sda8 (after sda7 is deleted) will
    // become sda5, sda6, sda7
    Partition* parentPartition = dynamic_cast< Partition* >( m_partition->parent() );
    if ( parentPartition && parentPartition->roles().has( PartitionRole::Extended ) )
    {
        parentPartition->adjustLogicalNumbers( m_partition->number(), -1 );
    }
}
