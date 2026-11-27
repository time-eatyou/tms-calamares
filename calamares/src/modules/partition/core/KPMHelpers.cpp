/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-FileCopyrightText: 2014      Aurélien Gâteau <agateau@kde.org>
 *   SPDX-FileCopyrightText: 2015-2016 Teo Mrnjavac <teo@kde.org>
 *   Copyright 2018-2019 Adriaan de Groot <groot@kde.org>
 *   SPDX-License-Identifier: GPL-3.0-or-later
 *
 *   Calamares is Free Software: see the License-Identifier above.
 *
 */

#include "core/KPMHelpers.h"
#include "core/StorageExecutionGuard.h"
#include "GlobalStorage.h"
#include "JobQueue.h"

#include "core/PartitionInfo.h"

#include "partition/PartitionIterator.h"
#include "partition/Sync.h"
#include "utils/Logger.h"
#include "utils/String.h"

#include <kpmcore/backend/corebackendmanager.h>
#include <kpmcore/core/device.h>
#include <kpmcore/core/partition.h>
#include <kpmcore/ops/createpartitiontableoperation.h>
#include <kpmcore/ops/deleteoperation.h>
#include <kpmcore/ops/newoperation.h>
#include <kpmcore/ops/setpartflagsoperation.h>
#include <QFileInfo>
#include <QDir>
#include <kpmcore/fs/filesystem.h>
#include <kpmcore/fs/filesystemfactory.h>
#include <kpmcore/fs/luks.h>
#include <kpmcore/util/externalcommand.h>

#include <qregularexpression.h>

using Calamares::Partition::PartitionIterator;

namespace KPMHelpers
{

Partition*
findPartitionByMountPoint( const QList< Device* >& devices, const QString& mountPoint )
{
    for ( auto device : devices )
    {
        for ( auto it = PartitionIterator::begin( device ); it != PartitionIterator::end( device ); ++it )
        {
            if ( PartitionInfo::mountPoint( *it ) == mountPoint )
            {
                return *it;
            }
        }
    }
    return nullptr;
}


Partition*
createNewPartition( PartitionNode* parent,
                    const Device& device,
                    const PartitionRole& role,
                    FileSystem::Type fsType,
                    const QString& fsLabel,
                    qint64 firstSector,
                    qint64 lastSector,
                    PartitionTable::Flags flags )
{
    FileSystem* fs = FileSystemFactory::create( fsType, firstSector, lastSector, device.logicalSize() );
    fs->setLabel( fsLabel );
    return new Partition( parent,
                          device,
                          role,
                          fs,
                          fs->firstSector(),
                          fs->lastSector(),
                          QString() /* path */,
                          KPM_PARTITION_FLAG( None ) /* availableFlags */,
                          QString() /* mountPoint */,
                          false /* mounted */,
                          flags /* activeFlags */,
                          KPM_PARTITION_STATE( New ) );
}


Partition*
createNewEncryptedPartition( PartitionNode* parent,
                             const Device& device,
                             const PartitionRole& role,
                             FileSystem::Type fsType,
                             const QString& fsLabel,
                             qint64 firstSector,
                             qint64 lastSector,
                             Config::LuksGeneration luksFsType,
                             const QString& passphrase,
                             PartitionTable::Flags flags )
{
    PartitionRole::Roles newRoles = role.roles();
    if ( !role.has( PartitionRole::Luks ) )
    {
        newRoles |= PartitionRole::Luks;
    }

    FileSystem::Type luksType = luksGenerationToFSName( luksFsType );

    FS::luks* fs = dynamic_cast< FS::luks* >(
        FileSystemFactory::create( luksType, firstSector, lastSector, device.logicalSize() ) );
    if ( !fs )
    {
        cError() << "cannot create LUKS filesystem. Giving up.";
        return nullptr;
    }

    fs->createInnerFileSystem( fsType );
    fs->setPassphrase( passphrase );
    fs->setLabel( fsLabel );
    Partition* p = new Partition( parent,
                                  device,
                                  PartitionRole( newRoles ),
                                  fs,
                                  fs->firstSector(),
                                  fs->lastSector(),
                                  QString() /* path */,
                                  KPM_PARTITION_FLAG( None ) /* availableFlags */,
                                  QString() /* mountPoint */,
                                  false /* mounted */,
                                  flags /* activeFlags */,
                                  KPM_PARTITION_STATE( New ) );
    return p;
}


Partition*
clonePartition( Device* device, Partition* partition )
{
    FileSystem* fs = FileSystemFactory::create(
        partition->fileSystem().type(), partition->firstSector(), partition->lastSector(), device->logicalSize() );
    return new Partition( partition->parent(),
                          *device,
                          partition->roles(),
                          fs,
                          fs->firstSector(),
                          fs->lastSector(),
                          partition->partitionPath(),
                          partition->activeFlags() );
}

SavePassphraseValue
savePassphrase( Partition* partition, const QString& passphrase )
{

    if ( passphrase.isEmpty() )
    {
        return SavePassphraseValue::EmptyPassphrase;
    }

    FS::luks* luksFs = dynamic_cast< FS::luks* >( &partition->fileSystem() );
    if ( luksFs == nullptr )
    {
        // No luks device
        return SavePassphraseValue::NotLuksPartition;
    }

    // Test the given passphrase
    if ( !luksFs->testPassphrase( partition->partitionPath(), passphrase ) )
    {
        // Save the existing passphrase
        luksFs->setPassphrase( passphrase );
    }
    else
    {
        return SavePassphraseValue::IncorrectPassphrase;
    }
    return SavePassphraseValue::NoError;
}

// Adapted from src/fs/luks.cpp cryptOpen which always opens a dialog to ask for a passphrase
QString
cryptOpen( Partition* partition )
{
    FS::luks* luksFs = dynamic_cast< FS::luks* >( &partition->fileSystem() );
    if ( luksFs == nullptr )
    {
        // No luks device
        return QString();
    }

    if ( luksFs->isCryptOpen() )
    {
        if ( !luksFs->mapperName().isEmpty() )
        {
            // Already decrypted
            return luksFs->mapperName();
        }
        else
        {
            cDebug() << Logger::SubEntry << "No mapper node found - reset cryptOpen";
            luksFs->setCryptOpen( false );
        }
    }

    if ( luksFs->passphrase().isEmpty() )
    {
        // No passphrase for decryption
        return QString();
    }

    // Decrypt the partition
    const QString deviceNode = partition->partitionPath();
    ExternalCommand openCmd( QStringLiteral( "cryptsetup" ),
                             { QStringLiteral( "open" ), deviceNode, luksFs->suggestedMapperName( deviceNode ) } );
    if ( ( openCmd.write( luksFs->passphrase().toLocal8Bit() + '\n' ) && openCmd.start( -1 )
           && openCmd.exitCode() == 0 ) )
    {
        luksFs->scan( deviceNode );
        if ( luksFs->mapperName().isEmpty() )
        {
            return QString();
        }
        luksFs->loadInnerFileSystem( luksFs->mapperName() );
        luksFs->setCryptOpen( luksFs->innerFS() != nullptr );
        if ( !luksFs->isCryptOpen() )
        {
            return QString();
        }
        return luksFs->mapperName();
    }
    return QString();
}

void
cryptClose( Partition* partition )
{
    FS::luks* luksFs = dynamic_cast< FS::luks* >( &partition->fileSystem() );
    if ( luksFs == nullptr )
    {
        // No luks device
        return;
    }

    if ( luksFs->mapperName().isEmpty() )
    {
        // Not opened
        return;
    }

    // Close the partition
    luksFs->cryptClose( partition->partitionPath() );
}

bool
cryptLabel( Partition* partition, const QString& label )
{
    int version = cryptVersion( partition );
    if ( version == 0 || label.isEmpty() )
    {
        return false;
    }

    if ( version == 1 )
    {
        QString mappedDevice = cryptOpen( partition );
        if ( !mappedDevice.isEmpty() )
        {
            // Label mapped device
            ExternalCommand openCmd( QStringLiteral( "e2label" ), { mappedDevice, label } );
            openCmd.start( -1 );
            cryptClose( partition );
            return true;
        }
    }
    else
    {
        ExternalCommand openCmd(
            QStringLiteral( "cryptsetup" ),
            { QStringLiteral( "config" ), partition->partitionPath(), QStringLiteral( "--label" ), label } );
        if ( openCmd.start( -1 ) && openCmd.exitCode() == 0 )
        {
            return true;
        }
    }
    return false;
}

int
cryptVersion( Partition* partition )
{
    if ( partition->fileSystem().type() != FileSystem::Luks )
    {
        return 0;
    }

    // Get luks version from header information
    int luksVersion = 1;
    ExternalCommand openCmd( QStringLiteral( "cryptsetup" ),
                             { QStringLiteral( "luksDump" ), partition->partitionPath() } );
    if ( openCmd.start( -1 ) && openCmd.exitCode() == 0 )
    {
        QRegularExpression re( QStringLiteral( R"(version:\s+(\d))" ), QRegularExpression::CaseInsensitiveOption );
        QRegularExpressionMatch rem = re.match( openCmd.output() );
        if ( rem.hasMatch() )
        {
            luksVersion = rem.captured( 1 ).toInt();
        }
    }
    return luksVersion;
}

FileSystem::Type
luksGenerationToFSName( Config::LuksGeneration luksGeneration )
{
    // Convert luksGenerationChoice from partition.conf into its
    // corresponding file system type from KPMCore.
    switch ( luksGeneration )
    {
    case Config::LuksGeneration::Luks2:
        return FileSystem::Type::Luks2;
    case Config::LuksGeneration::Luks1:
        return FileSystem::Type::Luks;
    default:
        cWarning() << "luksGeneration not supported, defaulting to \"luks\"";
        return FileSystem::Type::Luks;
    }
}


Calamares::JobResult
execute( Operation& operation, const QString& failureMessage )
{
    operation.setStatus( Operation::StatusRunning );

    Report report( nullptr );
    if ( operation.execute( report ) )
    {
        cDebug() << "KPMcore operation completed. Report:" << Logger::NoQuote << report.toText();
        return Calamares::JobResult::ok();
    }

    // Remove the === lines from the report by trimming them to empty
    QStringList l = report.toText().split( '\n' );
    std::for_each( l.begin(), l.end(), []( QString& s ) { Calamares::String::removeLeading( s, '=' ); } );

    cWarning() << "KPMcore operation failed. Report:" << Logger::NoQuote << l.join( '\n' );

    return Calamares::JobResult::error( failureMessage, l.join( '\n' ) );
}

Calamares::JobResult
execute( Operation& operation, const QString& failureMessage, Device* targetDevice, Partition* targetPartition )
{
    if ( !targetDevice )
    {
        return Calamares::JobResult::error( failureMessage, QStringLiteral( "The target device model is null." ) );
    }

    const auto expected = PartitionStorage::captureExecutionIdentity( targetDevice );
    if ( expected.deviceNode.isEmpty() || expected.capacity <= 0 || expected.logicalSectors <= 0
         || expected.logicalSectorSize <= 0 )
    {
        return Calamares::JobResult::error( failureMessage, QStringLiteral( "The target device geometry is invalid." ) );
    }

    QString probeError;
    if ( expected.stableId.startsWith( "md:" ) )
    {
        const auto plan = Calamares::JobQueue::instance()->globalStorage()->value( "storageRaidInstallPlan" ).toMap();
        if ( plan.value( "devicePath" ).toString() != expected.deviceNode
             || !PartitionStorage::validateRaidState( plan, &probeError ) )
        { return Calamares::JobResult::error( failureMessage, probeError ); }
    }
    const bool replacingWholeTable = dynamic_cast< CreatePartitionTableOperation* >( &operation );
    const bool targetValid = replacingWholeTable
        ? PartitionStorage::validateWholeDiskErase( expected.deviceNode, &probeError )
        : PartitionStorage::validatePlannedDevice( expected.deviceNode, &probeError );
    if ( !targetValid )
    {
        return Calamares::JobResult::error( failureMessage, probeError );
    }

    const qint64 targetStart = targetPartition ? targetPartition->firstSector() : -1;
    const qint64 targetLength = targetPartition ? targetPartition->length() : -1;
    QStringList writePaths { expected.deviceNode };
    if ( targetPartition && !targetPartition->partitionPath().isEmpty()
         && ( !dynamic_cast< NewOperation* >( &operation ) || QFileInfo::exists( targetPartition->partitionPath() ) ) )
    { writePaths.append( targetPartition->partitionPath() ); }
    if ( replacingWholeTable )
    {
        const QDir sys( "/sys/class/block/" + QFileInfo( expected.deviceNode ).fileName() );
        for ( const QString& name : sys.entryList( QDir::Dirs | QDir::NoDotAndDotDot ) )
        {
            if ( QFileInfo::exists( sys.filePath( name + "/partition" ) ) ) { writePaths.append( "/dev/" + name ); }
        }
    }
    QStringList allowedHolders;
    // Setting table flags does not invalidate a newly created LUKS mapping.
    // Permit only the mapper owned by this partition's filesystem object,
    // and still check that mapper itself for mounts, swap and other holders.
    if ( targetPartition && dynamic_cast< SetPartFlagsOperation* >( &operation ) )
    {
        if ( const auto* luks = dynamic_cast< const FS::luks* >( &targetPartition->fileSystem() );
             luks && luks->isCryptOpen() && QFileInfo::exists( luks->mapperName() ) )
        {
            const QString name = QFileInfo( QFileInfo( luks->mapperName() ).canonicalFilePath() ).fileName();
            const auto slaves = QDir( "/sys/class/block/" + name + "/slaves" ).entryList( QDir::Dirs | QDir::NoDotAndDotDot );
            if ( slaves == QStringList { QFileInfo( targetPartition->partitionPath() ).fileName() } )
            { allowedHolders.append( luks->mapperName() ); }
        }
    }
    if ( !PartitionStorage::verifyUnused( writePaths, &probeError, allowedHolders ) )
    { return Calamares::JobResult::error( failureMessage, probeError ); }
    operation.setStatus( Operation::StatusRunning );
    Report report( nullptr );
    const bool executed = operation.execute( report );
    Calamares::Partition::sync();

    QString postProbeError;
    const bool postProbeOk
        = PartitionStorage::probeBlockState( expected.deviceNode, QStringLiteral( "after KPMcore operation" ), &postProbeError );
    QString identityError;
    const bool identityOk = PartitionStorage::matchesExecutionIdentity( targetDevice, expected, &identityError );
    cDebug() << "KPMcore operation completed. Report:" << Logger::NoQuote << report.toText();

    if ( !postProbeOk || !identityOk )
    {
        const QString detail = QStringLiteral(
                                   "The storage state could not be independently verified after the operation; no "
                                   "automatic retry was attempted. %1 %2" )
                                   .arg( postProbeError, identityError );
        cWarning() << detail;
        return Calamares::JobResult::error( failureMessage, detail + QStringLiteral( "\n" ) + report.toText() );
    }
    if ( executed )
    {
        if ( replacingWholeTable )
        {
            const QString type = targetDevice->partitionTable()->type() == PartitionTable::gpt ? "gpt" : "dos";
            if ( !PartitionStorage::verifyEmptyTable( expected.deviceNode, type, &probeError ) )
            { return Calamares::JobResult::error( failureMessage, probeError ); }
        }
        if ( dynamic_cast< DeleteOperation* >( &operation ) && targetPartition
             && !PartitionStorage::verifyRemovedRange( expected.deviceNode, targetStart, targetLength, &probeError ) )
        { return Calamares::JobResult::error( failureMessage, probeError ); }
        // Compare only partitions targeted by this operation. Other preview
        // partitions may describe future operations and must not be rescanned.
        if ( !replacingWholeTable && !dynamic_cast< DeleteOperation* >( &operation ) )
        {
            for ( auto it = PartitionIterator::begin( targetDevice ); it != PartitionIterator::end( targetDevice ); ++it )
            {
                if ( operation.targets( **it ) && !( *it )->roles().has( PartitionRole::Unallocated )
                     && !PartitionStorage::verifyPartition( expected.deviceNode, ( *it )->partitionPath(),
                         ( *it )->firstSector(), ( *it )->length(), QString(), &probeError ) )
                {
                    return Calamares::JobResult::error( failureMessage, probeError );
                }
            }
        }
        if ( !PartitionStorage::acceptVerifiedState( expected.deviceNode, &probeError ) )
        {
            return Calamares::JobResult::error( failureMessage, probeError );
        }
        return Calamares::JobResult::ok();
    }

    QStringList lines = report.toText().split( '\n' );
    std::for_each( lines.begin(), lines.end(), []( QString& s ) { Calamares::String::removeLeading( s, '=' ); } );
    cWarning() << "KPMcore operation failed. Report:" << Logger::NoQuote << lines.join( '\n' );
    return Calamares::JobResult::error( failureMessage, lines.join( '\n' ) );
}


}  // namespace KPMHelpers
