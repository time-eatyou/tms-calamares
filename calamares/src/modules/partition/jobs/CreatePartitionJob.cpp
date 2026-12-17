/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-FileCopyrightText: 2014 Aurélien Gâteau <agateau@kde.org>
 *   SPDX-FileCopyrightText: 2015 Teo Mrnjavac <teo@kde.org>
 *   SPDX-FileCopyrightText: 2017 2020, Adriaan de Groot <groot@kde.org>
 *   SPDX-License-Identifier: GPL-3.0-or-later
 *
 *   Calamares is Free Software: see the License-Identifier above.
 *
 */

#include "CreatePartitionJob.h"

#include "core/PartedBackend.h"
#include "core/PartitionTool.h"

#include "core/KPMHelpers.h"
#include "core/PartitionInfo.h"
#include "core/StorageExecutionGuard.h"

#include "partition/FileSystem.h"
#include "partition/PartitionQuery.h"
#include "partition/Sync.h"
#include "utils/Logger.h"
#include "utils/System.h"
#include "utils/Units.h"

#include <kpmcore/core/device.h>
#include <kpmcore/core/lvmdevice.h>
#include <kpmcore/core/partition.h>
#include <kpmcore/core/partitiontable.h>
#include <kpmcore/fs/filesystem.h>
#include <kpmcore/ops/newoperation.h>
#include <kpmcore/util/report.h>
#include <kpmcore/jobs/job.h>

#include <qcoreapplication.h>
#include <QFileInfo>
#include <qregularexpression.h>

using Calamares::Partition::untranslatedFS;
using Calamares::Partition::userVisibleFS;

/** @brief Create a ZFS partition through the Calamares-owned sfdisk path. */
static Calamares::JobResult
createZfs( Partition* partition, Device* device )
{
    const auto expected = PartitionStorage::captureExecutionIdentity( device );
    QString probeError;
    if ( !PartitionStorage::validatePlannedDevice( expected.deviceNode, &probeError )
         || !PartitionStorage::verifyUnused( { expected.deviceNode }, &probeError ) )
    {
        return Calamares::JobResult::error(
            QCoreApplication::translate( CreatePartitionJob::staticMetaObject.className(), "Cannot verify the target disk" ),
            probeError );
    }

    const QString input = QStringLiteral( "start=%1 size=%2\n" )
                              .arg( QString::number( partition->firstSector() ),
                                    QString::number( partition->length() ) );
    const QStringList command { "sfdisk", "--append", "--force", partition->devicePath() };
    cDebug() << "ZFS sfdisk command:" << Logger::RedactedCommand( command ) << "stdin:" << Logger::NoQuote << input;
    auto r = Calamares::System::runCommand( Calamares::System::RunLocation::RunInHost,
                                            command,
                                            QString(),
                                            input,
                                            std::chrono::seconds( 5 ) );
    cDebug() << "ZFS sfdisk result: exit" << r.getExitCode() << "output:" << Logger::NoQuote << r.getOutput();
    if ( r.getExitCode() != 0 )
    {
        return Calamares::JobResult::error(
            QCoreApplication::translate( CreatePartitionJob::staticMetaObject.className(),
                                         "Failed to create partition" ),
            QCoreApplication::translate( CreatePartitionJob::staticMetaObject.className(),
                                         "Failed to create zfs partition with output: "
                                             + r.getOutput().toLocal8Bit() ) );
    }

    Calamares::Partition::sync();
    if ( !PartitionStorage::probeBlockState( expected.deviceNode, QStringLiteral( "after ZFS sfdisk operation" ), &probeError )
         || !PartitionStorage::matchesExecutionIdentity( device, expected, &probeError ) )
    {
        return Calamares::JobResult::error(
            QCoreApplication::translate( CreatePartitionJob::staticMetaObject.className(), "Cannot verify the target disk" ),
            QCoreApplication::translate( CreatePartitionJob::staticMetaObject.className(),
                                         "sfdisk reported a write, but the target disk could not be verified. "
                                         "The operation will not be retried. " )
                + probeError );
    }

    // Now we need to do some things that would normally be done by kpmcore

    // First we get the device node from the output and set it as the partition path
    QString deviceNode;
    {
        QRegularExpression re( QStringLiteral( "Created a new partition (\\d+)" ) );
        QRegularExpressionMatch rem = re.match( r.getOutput() );

        if ( rem.hasMatch() )
        {
            if ( partition->devicePath().back().isDigit() )
            {
                deviceNode = partition->devicePath() + QLatin1Char( 'p' ) + rem.captured( 1 );
            }
            else
            {
                deviceNode = partition->devicePath() + rem.captured( 1 );
            }
        }
        partition->setPartitionPath( deviceNode );
    }
    if ( deviceNode.isEmpty() || !QFileInfo::exists( deviceNode ) )
    {
        return Calamares::JobResult::error(
            QCoreApplication::translate( CreatePartitionJob::staticMetaObject.className(),
                                         "Partition node did not appear" ),
            QCoreApplication::translate( CreatePartitionJob::staticMetaObject.className(),
                                         "sfdisk reported a write, but the expected partition node is missing. "
                                         "The disk state is not retried automatically." ) );
    }
    // If it is a gpt device, set the partition UUID
    if ( device->partitionTable()->type() == PartitionTable::gpt && partition->uuid().isEmpty() )
    {
        const QStringList listCommand { "sfdisk", "--list", "--output", "Device,UUID", partition->devicePath() };
        cDebug() << "ZFS sfdisk command:" << Logger::RedactedCommand( listCommand );
        r = Calamares::System::instance()->runCommand(
            listCommand, std::chrono::seconds( 5 ) );
        cDebug() << "ZFS sfdisk result: exit" << r.getExitCode() << "output:" << Logger::NoQuote << r.getOutput();
        if ( r.getExitCode() == 0 )
        {
            QRegularExpression re( deviceNode + QStringLiteral( " +(.+)" ) );
            QRegularExpressionMatch rem = re.match( r.getOutput() );

            if ( rem.hasMatch() )
            {
                partition->setUUID( rem.captured( 1 ) );
            }
        }
    }

    if ( !PartitionStorage::verifyPartition( expected.deviceNode, deviceNode, partition->firstSector(),
         partition->length(), QString(), &probeError )
         || !PartitionStorage::acceptVerifiedState( expected.deviceNode, &probeError ) )
    {
        return Calamares::JobResult::error( QStringLiteral( "Cannot verify the created ZFS partition" ), probeError );
    }
    return Calamares::JobResult::ok();
}

CreatePartitionJob::CreatePartitionJob( Device* device, Partition* partition )
    : PartitionJob( partition )
    , m_device( device )
{
}

static QString
prettyGptType( const Partition* partition )
{
    static const QMap< QString, QString > gptTypePrettyStrings = {
        { "44479540-f297-41b2-9af7-d131d5f0458a", "Linux Root Partition (x86)" },
        { "4f68bce3-e8cd-4db1-96e7-fbcaf984b709", "Linux Root Partition (x86-64)" },
        { "69dad710-2ce4-4e3c-b16c-21a1d49abed3", "Linux Root Partition (32-bit ARM)" },
        { "b921b045-1df0-41c3-af44-4c6f280d3fae", "Linux Root Partition (64-bit ARM)" },
        { "993d8d3d-f80e-4225-855a-9daf8ed7ea97", "Linux Root Partition (Itanium/IA-64)" },
        { "d13c5d3b-b5d1-422a-b29f-9454fdc89d76", "Linux Root Verity Partition (x86)" },
        { "2c7357ed-ebd2-46d9-aec1-23d437ec2bf5", "Linux Root Verity Partition (x86-64)" },
        { "7386cdf2-203c-47a9-a498-f2ecce45a2d6", "Linux Root Verity Partition (32-bit ARM)" },
        { "df3300ce-d69f-4c92-978c-9bfb0f38d820", "Linux Root Verity Partition (64-bit ARM/AArch64)" },
        { "86ed10d5-b607-45bb-8957-d350f23d0571", "Linux Root Verity Partition (Itanium/IA-64)" },
        { "75250d76-8cc6-458e-bd66-bd47cc81a812", "Linux /usr Partition (x86)" },
        { "8484680c-9521-48c6-9c11-b0720656f69e", "Linux /usr Partition (x86-64)" },
        { "7d0359a3-02b3-4f0a-865c-654403e70625", "Linux /usr Partition (32-bit ARM)" },
        { "b0e01050-ee5f-4390-949a-9101b17104e9", "Linux /usr Partition (64-bit ARM/AArch64)" },
        { "4301d2a6-4e3b-4b2a-bb94-9e0b2c4225ea", "Linux /usr Partition (Itanium/IA-64)" },
        { "8f461b0d-14ee-4e81-9aa9-049b6fb97abd", "Linux /usr Verity Partition (x86)" },
        { "77ff5f63-e7b6-4633-acf4-1565b864c0e6", "Linux /usr Verity Partition (x86-64)" },
        { "c215d751-7bcd-4649-be90-6627490a4c05", "Linux /usr Verity Partition (32-bit ARM)" },
        { "6e11a4e7-fbca-4ded-b9e9-e1a512bb664e", "Linux /usr Verity Partition (64-bit ARM/AArch64)" },
        { "6a491e03-3be7-4545-8e38-83320e0ea880", "Linux /usr Verity Partition (Itanium/IA-64)" },
        { "933ac7e1-2eb4-4f13-b844-0e14e2aef915", "Linux Home Partition" },
        { "3b8f8425-20e0-4f3b-907f-1a25a76f98e8", "Linux Server Data Partition" },
        { "4d21b016-b534-45c2-a9fb-5c16e091fd2d", "Linux Variable Data Partition" },
        { "7ec6f557-3bc5-4aca-b293-16ef5df639d1", "Linux Temporary Data Partition" },
        { "0657fd6d-a4ab-43c4-84e5-0933c84b4f4f", "Linux Swap" },
        { "c12a7328-f81f-11d2-ba4b-00a0c93ec93b", "EFI System Partition" },
        { "bc13c2ff-59e6-4262-a352-b275fd6f7172", "Extended Boot Loader Partition" },
        { "0fc63daf-8483-4772-8e79-3d69d8477de4", "Other Data Partitions" },
        { "ebd0a0a2-b9e5-4433-87c0-68b6b72699c7", "Microsoft basic data" },
    };

    auto type = partition->type();
    return gptTypePrettyStrings.value( type.toLower(), type );
}

static QString
prettyGptEntries( const Partition* partition )
{
    if ( !partition )
    {
        return QString();
    }

    QStringList list;

    if ( !partition->label().isEmpty() )
    {
        list += partition->label();
    }

    QString type = prettyGptType( partition );
    if ( !type.isEmpty() )
    {
        list += type;
    }

    return list.join( QStringLiteral( ", " ) );
}

QString
CreatePartitionJob::prettyName() const
{
    const PartitionTable* table = Calamares::Partition::getPartitionTable( m_partition );
    if ( table && table->type() == PartitionTable::TableType::gpt )
    {
        QString entries = prettyGptEntries( m_partition );
        if ( !entries.isEmpty() )
        {
            return tr( "Create new %1MiB partition on %3 (%2) with entries %4", "@title" )
                .arg( Calamares::BytesToMiB( m_partition->capacity() ) )
                .arg( m_device->name() )
                .arg( m_device->deviceNode() )
                .arg( entries );
        }
        else
        {
            return tr( "Create new %1MiB partition on %3 (%2)", "@title" )
                .arg( Calamares::BytesToMiB( m_partition->capacity() ) )
                .arg( m_device->name() )
                .arg( m_device->deviceNode() );
        }
    }

    return tr( "Create new %2MiB partition on %4 (%3) with file system %1", "@title" )
        .arg( userVisibleFS( m_partition->fileSystem() ) )
        .arg( Calamares::BytesToMiB( m_partition->capacity() ) )
        .arg( m_device->name() )
        .arg( m_device->deviceNode() );
}

QString
CreatePartitionJob::prettyDescription() const
{
    const PartitionTable* table = Calamares::Partition::getPartitionTable( m_partition );
    if ( table && table->type() == PartitionTable::TableType::gpt )
    {
        QString entries = prettyGptEntries( m_partition );
        if ( !entries.isEmpty() )
        {
            return tr( "Create new <strong>%1MiB</strong> partition on <strong>%3</strong> (%2) with entries "
                       "<em>%4</em>",
                       "@info" )
                .arg( Calamares::BytesToMiB( m_partition->capacity() ) )
                .arg( m_device->name() )
                .arg( m_device->deviceNode() )
                .arg( entries );
        }
        else
        {
            return tr( "Create new <strong>%1MiB</strong> partition on <strong>%3</strong> (%2)", "@info" )
                .arg( Calamares::BytesToMiB( m_partition->capacity() ) )
                .arg( m_device->name() )
                .arg( m_device->deviceNode() );
        }
    }

    return tr( "Create new <strong>%2MiB</strong> partition on <strong>%4</strong> "
               "(%3) with file system <strong>%1</strong>",
               "@info" )
        .arg( userVisibleFS( m_partition->fileSystem() ) )
        .arg( Calamares::BytesToMiB( m_partition->capacity() ) )
        .arg( m_device->name() )
        .arg( m_device->deviceNode() );
}

QString
CreatePartitionJob::prettyStatusMessage() const
{
    const PartitionTable* table = Calamares::Partition::getPartitionTable( m_partition );
    if ( table && table->type() == PartitionTable::TableType::gpt )
    {
        QString type = prettyGptType( m_partition );
        if ( type.isEmpty() )
        {
            type = m_partition->label();
        }
        if ( type.isEmpty() )
        {
            type = userVisibleFS( m_partition->fileSystem() );
        }

        return tr( "Creating new %1 partition on %2…", "@status" ).arg( type ).arg( m_device->deviceNode() );
    }

    return tr( "Creating new %1 partition on %2…", "@status" )
        .arg( userVisibleFS( m_partition->fileSystem() ) )
        .arg( m_device->deviceNode() );
}

namespace
{
class VerifyCreatedPartitionJob : public ::Job
{
public:
    VerifyCreatedPartitionJob( Device& device, Partition* partition ) : m_device( device ), m_partition( partition ) {}
    QString description() const override { return QStringLiteral( "Verify the created partition before formatting" ); }
    bool run( Report& parent ) override
    {
        Report* report = jobStarted( parent );
        const auto settle = Calamares::System::runCommand( { "udevadm", "settle", "--timeout=10" }, std::chrono::seconds( 12 ) );
        QString reason;
        const bool ok = settle.getExitCode() == 0
            && PartitionStorage::matchesExecutionIdentity( &m_device, PartitionStorage::captureExecutionIdentity( &m_device ), &reason )
            && PartitionStorage::verifyPartition( m_device.deviceNode(), m_partition->partitionPath(),
                 m_partition->firstSector(), m_partition->length(), m_partition->type(), &reason )
            && PartitionStorage::verifyUnused( { m_partition->partitionPath() }, &reason );
        if ( !ok ) { cWarning() << "Refusing filesystem creation:" << reason; }
        jobFinished( *report, ok );
        return ok;
    }
private:
    Device& m_device;
    Partition* m_partition;
};

class VerifiedNewOperation : public NewOperation
{
public:
    VerifiedNewOperation( Device& device, Partition* partition ) : NewOperation( device, partition )
    {
        // Insert a rejecting job at the backend's filesystem boundary. Never
        // rely on localized job descriptions or change the backend's ownership.
        const void* filesystemJob = createFileSystemJob();
        for ( int i = 0; i < jobs().size(); ++i )
        {
            if ( static_cast< const void* >( jobs().at( i ) ) == filesystemJob )
            {
                jobs().insert( i, new VerifyCreatedPartitionJob( device, partition ) );
                m_guarded = true;
                break;
            }
        }
        // Unformatted/extended partitions legitimately have no filesystem job.
        m_guarded = m_guarded || !filesystemJob;
    }
    bool execute( Report& report ) override
    {
        return m_guarded && NewOperation::execute( report );
    }
private:
    bool m_guarded = false;
};
}

Calamares::JobResult
CreatePartitionJob::exec()
{
    if ( PartitionTool::isPartedSelected() )
    {
        return PartedBackend::createPartition( m_device, m_partition );
    }

    // kpmcore doesn't currently handle this case properly so for now, we manually create the partion
    // The zfs module can later deal with creating a zpool in the partition
    if ( m_partition->fileSystem().type() == FileSystem::Type::Zfs )
    {
        return createZfs( m_partition, m_device );
    }

    return KPMHelpers::execute(
        VerifiedNewOperation( *m_device, m_partition ),
        tr( "The installer failed to create partition on disk '%1'.", "@info" ).arg( m_device->name() ),
        m_device, m_partition );
}

void
CreatePartitionJob::updatePreview()
{
    m_device->partitionTable()->removeUnallocated();
    m_partition->parent()->insert( m_partition );
    m_device->partitionTable()->updateUnallocated( *m_device );
}
