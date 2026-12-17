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

#include "CreatePartitionTableJob.h"

#include "core/PartedBackend.h"
#include "core/PartitionTool.h"

#include "partition/PartitionIterator.h"
#include "core/PartitionTablePolicy.h"
#include "GlobalStorage.h"
#include "JobQueue.h"
#include "utils/Logger.h"
#include "utils/System.h"

#include "core/KPMHelpers.h"
#include "core/RaidProbe.h"

#include <kpmcore/core/device.h>
#include <kpmcore/core/partition.h>
#include <kpmcore/core/partitiontable.h>
#include <kpmcore/core/softwareraid.h>
#include <kpmcore/fs/filesystem.h>
#include <kpmcore/ops/createpartitiontableoperation.h>
#include <kpmcore/util/report.h>

// Qt
#include <QProcess>
#include <QDir>

using Calamares::Partition::PartitionIterator;

CreatePartitionTableJob::CreatePartitionTableJob( Device* device, PartitionTable::TableType type )
    : m_device( device )
    , m_type( type )
{
}

QString
CreatePartitionTableJob::prettyName() const
{
    return tr( "Creating new %1 partition table on %2…", "@status" )
        .arg( PartitionTable::tableTypeToName( m_type ) )
        .arg( m_device->deviceNode() );
}

QString
CreatePartitionTableJob::prettyDescription() const
{
    return tr( "Creating new <strong>%1</strong> partition table on <strong>%2</strong> (%3)…", "@status" )
        .arg( PartitionTable::tableTypeToName( m_type ).toUpper() )
        .arg( m_device->deviceNode() )
        .arg( m_device->name() );
}

QString
CreatePartitionTableJob::prettyStatusMessage() const
{
    return tr( "Creating new %1 partition table on %2…", "@status" )
        .arg( PartitionTable::tableTypeToName( m_type ).toUpper() )
        .arg( m_device->deviceNode() );
}

Calamares::JobResult
CreatePartitionTableJob::exec()
{

    if ( !m_device )
    {
        return Calamares::JobResult::error( tr( "The installer cannot create a partition table without a valid "
                                                "device model." ) );
    }

    const bool knownRaidMember = Calamares::JobQueue::instance() && Calamares::JobQueue::instance()->globalStorage()
        ? PartitionRaid::isSnapshotMember(
            Calamares::JobQueue::instance()->globalStorage()->value( "storageRaidSnapshot" ).toList(),
            m_device->deviceNode() )
        : false;
    const auto* storage = Calamares::JobQueue::instance() ? Calamares::JobQueue::instance()->globalStorage() : nullptr;
    const bool executedRaidRelease
        = storage && storage->value( "storageDeferredRaidDismantledDisk" ).toString() == m_device->deviceNode();
    if ( m_device->type() == Device::Type::SoftwareRAID_Device || m_device->type() == Device::Type::FakeRAID_Device
         || ( SoftwareRAID::isRaidMember( m_device->deviceNode() ) && !executedRaidRelease )
         || SoftwareRAID::isRaidPath( m_device->deviceNode() ) || ( knownRaidMember && !executedRaidRelease ) )
    {
        return Calamares::JobResult::error( tr( "The installer will not create a partition table on a software RAID device." ),
                                            m_device->deviceNode() );
    }

    const bool efiSystem = QDir( QStringLiteral( "/sys/firmware/efi/efivars" ) ).exists()
        || ( Calamares::JobQueue::instance() && Calamares::JobQueue::instance()->globalStorage()
             && Calamares::JobQueue::instance()->globalStorage()->value( "armInstall" ).toBool() );
    const auto firmware = !QDir( QStringLiteral( "/sys/firmware" ) ).exists()
        ? PartitionTablePolicy::FirmwareMode::Unknown
        : ( efiSystem ? PartitionTablePolicy::FirmwareMode::Uefi : PartitionTablePolicy::FirmwareMode::Bios );
    const auto policy = PartitionTablePolicy::decide( m_device->capacity(),
                                                      m_device->totalLogical(),
                                                      m_device->logicalSize(),
                                                      firmware,
                                                      m_type );
    if ( !policy.valid )
    {
        return Calamares::JobResult::error( tr( "The partition-table operation was blocked by the storage policy." ),
                                            policy.error );
    }

    PartitionTable* table = m_device->partitionTable();
    if ( !table )
    {
        return Calamares::JobResult::error( tr( "The installer cannot create a partition table without a valid "
                                                "partition-table model." ) );
    }

    const qint64 firstUsable = PartitionTable::defaultFirstUsable( *m_device, m_type );
    const qint64 lastUsable = PartitionTable::defaultLastUsable( *m_device, m_type );
    if ( firstUsable < 0 || lastUsable < firstUsable || lastUsable >= m_device->totalLogical() )
    {
        return Calamares::JobResult::error( tr( "The partition backend returned an invalid usable-sector range." ),
                                            QStringLiteral( "first=%1 last=%2 total=%3" )
                                                .arg( firstUsable )
                                                .arg( lastUsable )
                                                .arg( m_device->totalLogical() ) );
    }

    cDebug() << "Partition-table operation target:" << m_device->deviceNode() << "requested type"
             << PartitionTable::tableTypeToName( m_type ) << "capacity" << m_device->capacity() << "logical sectors"
             << m_device->totalLogical() << "sector size" << m_device->logicalSize();

    if ( Logger::logLevelEnabled( Logger::LOGDEBUG ) )
    {
        cDebug() << "Creating new partition table of type" << table->typeName() << ", uncommitted partitions:";
        for ( auto it = PartitionIterator::begin( table ); it != PartitionIterator::end( table ); ++it )
        {
            cDebug() << Logger::SubEntry << ( ( *it ) ? ( *it )->deviceNode() : QString( "<null device>" ) );
        }

        auto lsblkResult = Calamares::System::runCommand( { "lsblk" }, std::chrono::seconds( 30 ) );
        cDebug() << Logger::SubEntry << "lsblk output:\n" << Logger::NoQuote << lsblkResult.getOutput();

        auto mountResult = Calamares::System::runCommand( { "mount" }, std::chrono::seconds( 30 ) );
        cDebug() << Logger::SubEntry << "mount output:\n" << Logger::NoQuote << mountResult.getOutput();
    }

    if ( PartitionTool::isPartedSelected() )
    {
        return PartedBackend::createPartitionTable( m_device, m_type );
    }

    return KPMHelpers::execute(
        CreatePartitionTableOperation( *m_device, table ),
        tr( "The installer failed to create a partition table on %1." ).arg( m_device->name() ),
        m_device );
}

void
CreatePartitionTableJob::updatePreview()
{
    // Device takes ownership of its table, but does not destroy the current
    // one when setPartitionTable() is called, so do it ourself
    delete m_device->partitionTable();
    m_device->setPartitionTable( createTable() );
    m_device->partitionTable()->updateUnallocated( *m_device );
}

PartitionTable*
CreatePartitionTableJob::createTable()
{
    cDebug() << "CreatePartitionTableJob::createTable trying to make table for device" << m_device->deviceNode();
    return new PartitionTable( m_type,
                               PartitionTable::defaultFirstUsable( *m_device, m_type ),
                               PartitionTable::defaultLastUsable( *m_device, m_type ) );
}
