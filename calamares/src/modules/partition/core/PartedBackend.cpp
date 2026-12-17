/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "PartedBackend.h"

#include "StorageExecutionGuard.h"

#include "GlobalStorage.h"
#include "JobQueue.h"
#include "partition/Sync.h"
#include "utils/Logger.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonArray>
#include <QProcess>
#include <QSet>
#include <QStandardPaths>
#include <QThread>

#include <kpmcore/core/device.h>
#include <kpmcore/core/partition.h>
#include <kpmcore/fs/luks.h>
#include <kpmcore/util/report.h>

#include <algorithm>

namespace PartedBackend
{
namespace
{
using Calamares::JobResult;
using namespace PartitionStorage;

bool
fail( QString* reason, const QString& message )
{
    if ( reason )
    {
        *reason = message;
    }
    return false;
}

bool
runCommand( const QStringList& command, int timeout, QByteArray& output, QString* reason )
{
    auto environment = QProcessEnvironment::systemEnvironment();
    for ( const auto* variable : { "LC_ALL", "LANG", "LANGUAGE" } )
    {
        environment.insert( variable, QStringLiteral( "C" ) );
    }

    QProcess process;
    process.setProcessEnvironment( environment );
    process.setProcessChannelMode( QProcess::MergedChannels );
    QElapsedTimer elapsed;
    elapsed.start();
    process.start( command.first(), command.mid( 1 ), QIODevice::ReadOnly );
    const bool started = process.waitForStarted( timeout );
    const bool finished = started && process.waitForFinished( qMax( 0, timeout - int( elapsed.elapsed() ) ) );
    const bool timedOut = !finished && process.error() == QProcess::Timedout;
    if ( process.state() != QProcess::NotRunning )
    {
        process.kill();
        process.waitForFinished( 2000 );
    }

    output = process.readAll();
    const int exitCode = started ? process.exitCode() : -1;
    const QString diagnostic = QString::fromUtf8( output ).trimmed();
    if ( finished && process.exitStatus() == QProcess::NormalExit && exitCode == 0 )
    {
        cDebug() << command << "exited with" << exitCode << diagnostic;
        return true;
    }

    const QString message = timedOut
        ? QCoreApplication::translate( "PartedBackend", "Command timed out: %1" ).arg( command.join( ' ' ) )
        : QCoreApplication::translate( "PartedBackend", "Command failed (exit code %1): %2" )
              .arg( exitCode )
              .arg( command.join( ' ' ) );
    const QString details = diagnostic.isEmpty() ? process.errorString() : diagnostic;
    cWarning() << command << "exited with" << exitCode << details;
    return fail( reason, message + '\n' + details );
}

bool
writeCommand( const QStringList& command, QString& reason )
{
    QByteArray output;
    return runCommand( command, 30000, output, &reason );
}

bool
writeParted( const QString& disk, const QStringList& arguments, QString& reason )
{
    return writeCommand( QStringList { "parted", "--script", disk } + arguments, reason );
}

// parted's CLI tokenizes its argv contents again, even without a shell.
QString
partedNameArgument( QString name )
{
    name.replace( '\\', QStringLiteral( "\\\\" ) );
    name.replace( '"', QStringLiteral( "\\\"" ) );
    return '"' + name + '"';
}

QStringList
machineFields( const QString& line )
{
    if ( !line.endsWith( ';' ) )
    {
        return {};
    }
    QStringList fields { QString() };
    for ( qsizetype i = 0; i < line.size() - 1; ++i )
    {
        const QChar ch = line.at( i );
        if ( ch == ':' )
        {
            fields.append( QString() );
        }
        else if ( ch == '\\' && i + 1 < line.size() - 1 && ( line.at( i + 1 ) == ':' || line.at( i + 1 ) == '\\' ) )
        {
            fields.last().append( line.at( ++i ) );
        }
        else
        {
            fields.last().append( ch );
        }
    }
    return fields;
}

qint64
sectorCount( const QString& field )
{
    bool ok = false;
    const qint64 value = field.endsWith( 's' ) ? field.chopped( 1 ).toLongLong( &ok ) : -1;
    return ok && value >= 0 ? value : -1;
}

struct FlagMapping
{
    PartitionTable::Flag flag;
    const char* gpt;
    const char* dos;
    const char* name;
};

constexpr FlagMapping flagMappings[] = {
    { PartitionTable::Boot, "esp", "boot", "boot" },
    { PartitionTable::Root, nullptr, nullptr, "root" },
    { PartitionTable::Swap, "swap", nullptr, "swap" },
    { PartitionTable::Hidden, "hidden", "hidden", "hidden" },
    { PartitionTable::Raid, "raid", "raid", "raid" },
    { PartitionTable::Lvm, "lvm", "lvm", "lvm" },
    { PartitionTable::Lba, nullptr, "lba", "lba" },
    { PartitionTable::HpService, "hp-service", nullptr, "hp-service" },
    { PartitionTable::Palo, nullptr, "palo", "palo" },
    { PartitionTable::Prep, "prep", "prep", "prep" },
    { PartitionTable::MsftReserved, "msftres", nullptr, "msftres" },
    { PartitionTable::BiosGrub, "bios_grub", nullptr, "bios_grub" },
    { PartitionTable::AppleTvRecovery, "atvrecv", nullptr, "atvrecv" },
    { PartitionTable::Diag, "diag", "diag", "diag" },
    { PartitionTable::LegacyBoot, "legacy_boot", nullptr, "legacy_boot" },
    { PartitionTable::MsftData, "msftdata", nullptr, "msftdata" },
    { PartitionTable::Irst, "irst", "irst", "irst" },
};

const char*
flagName( PartitionTable::TableType tableType, const FlagMapping& mapping )
{
    if ( tableType == PartitionTable::gpt )
    {
        return mapping.gpt;
    }
    return tableType == PartitionTable::msdos ? mapping.dos : nullptr;
}

PartitionTable::TableType
tableTypeForLabel( const QString& label )
{
    if ( label == "gpt" )
    {
        return PartitionTable::gpt;
    }
    return label == "msdos" ? PartitionTable::msdos : PartitionTable::unknownTableType;
}

bool
flagTarget( PartitionTable::TableType type, PartitionTable::Flags flags, QStringList& target, QString& reason )
{
    QStringList unsupported;
    target = mapFlagsToParted( type, flags, &unsupported );
    return unsupported.isEmpty()
        || fail( &reason,
                 QCoreApplication::translate( "PartedBackend", "Unsupported partition flags: %1" )
                     .arg( unsupported.join( ", " ) ) );
}

QStringList
canonicalFlags( PartitionTable::TableType type, QStringList flags )
{
    if ( type == PartitionTable::gpt && flags.removeAll( "boot" ) && !flags.contains( "esp" ) )
    {
        flags.append( "esp" );
    }
    return flags;
}

bool
applyFlags( const QString& disk,
            PartitionTable::TableType type,
            const MachinePartition& partition,
            const QStringList& target,
            QString& reason )
{
    const auto current = canonicalFlags( type, partition.flags );
    const QString number = QString::number( partition.number );
    for ( const auto& flag : target )
    {
        if ( !current.contains( flag ) && !writeParted( disk, { "set", number, flag, "on" }, reason ) )
        {
            return false;
        }
    }

    for ( const auto& mapping : flagMappings )
    {
        const QString flag = QString::fromLatin1( flagName( type, mapping ) );
        if ( !flag.isEmpty() && current.contains( flag ) && !target.contains( flag )
             && !writeParted( disk, { "set", number, flag, "off" }, reason ) )
        {
            return false;
        }
    }
    return true;
}

bool
validIdentity( const ExecutionIdentity& identity, QString& reason )
{
    return ( !identity.deviceNode.isEmpty() && identity.capacity > 0 && identity.logicalSectors > 0
             && identity.logicalSectorSize > 0 )
        || fail( &reason, QCoreApplication::translate( "PartedBackend", "The target device geometry is invalid." ) );
}

bool
validatePlannedTarget( const ExecutionIdentity& identity, QString& reason )
{
    if ( identity.stableId.startsWith( "md:" ) )
    {
        const auto* storage = Calamares::JobQueue::instanceGlobalStorage();
        const auto plan = storage ? storage->value( "storageRaidInstallPlan" ).toMap() : QVariantMap();
        if ( plan.value( "devicePath" ).toString() != identity.deviceNode )
        {
            return fail(
                &reason,
                QCoreApplication::translate( "PartedBackend", "The target array does not match the RAID plan." ) );
        }
        if ( !validateRaidState( plan, &reason ) )
        {
            return false;
        }
    }
    return validatePlannedDevice( identity.deviceNode, &reason );
}

bool
verifyIdentityAfterWrite( const Device* device, const ExecutionIdentity& identity, QString& reason )
{
    return probeBlockState( identity.deviceNode, QStringLiteral( "after parted operation" ), &reason )
        && matchesExecutionIdentity( device, identity, &reason );
}

const MachinePartition*
findPartition( const MachineTable& table, const Partition& partition, QString& reason )
{
    const auto first = partition.firstSector();
    const auto length = partition.length();
    const auto it = std::find_if( table.partitions.cbegin(),
                                  table.partitions.cend(),
                                  [ first, length ]( const auto& p )
                                  { return p.firstSector == first && p.lengthSectors == length; } );
    if ( it == table.partitions.cend()
         || std::any_of( it + 1,
                         table.partitions.cend(),
                         [ first, length ]( const auto& p )
                         { return p.firstSector == first && p.lengthSectors == length; } ) )
    {
        reason = QCoreApplication::translate( "PartedBackend", "Cannot uniquely identify the planned partition on %1." )
                     .arg( table.deviceNode );
        return nullptr;
    }
    return &*it;
}

QStringList
allowedLuksHolders( const Partition& partition )
{
    const auto* luks = dynamic_cast< const FS::luks* >( &partition.fileSystem() );
    if ( luks && luks->isCryptOpen() && QFileInfo::exists( luks->mapperName() ) )
    {
        const QString name = QFileInfo( QFileInfo( luks->mapperName() ).canonicalFilePath() ).fileName();
        const auto slaves
            = QDir( "/sys/class/block/" + name + "/slaves" ).entryList( QDir::Dirs | QDir::NoDotAndDotDot );
        if ( slaves == QStringList { QFileInfo( partition.partitionPath() ).fileName() } )
        {
            return { luks->mapperName() };
        }
    }
    return {};
}
}  // namespace

bool
parseMachineOutput( const QByteArray& output, MachineTable& table, QString* reason )
{
    const auto invalid = [ reason ]
    { return fail( reason, QCoreApplication::translate( "PartedBackend", "Invalid parted machine output." ) ); };
    table = {};
    MachineTable parsed;
    bool hasHeader = false;
    QSet< int > numbers;
    for ( const auto& rawLine : output.split( '\n' ) )
    {
        const QString line = QString::fromUtf8( rawLine ).trimmed();
        if ( line.isEmpty() || line.startsWith( "Warning: " ) )
        {
            continue;
        }
        if ( !hasHeader )
        {
            if ( line != "BYT;" )
            {
                return invalid();
            }
            hasHeader = true;
            continue;
        }

        const auto fields = machineFields( line );
        if ( parsed.deviceNode.isEmpty() )
        {
            if ( fields.size() != 8 || fields[ 0 ].isEmpty() || fields[ 5 ].isEmpty() )
            {
                return invalid();
            }
            parsed.deviceNode = fields[ 0 ];
            parsed.totalSectors = sectorCount( fields[ 1 ] );
            parsed.logicalSectorSize = fields[ 3 ].toLongLong();
            parsed.physicalSectorSize = fields[ 4 ].toLongLong();
            parsed.labelType = fields[ 5 ].toLower();
            if ( parsed.totalSectors <= 0 || parsed.logicalSectorSize <= 0 || parsed.physicalSectorSize <= 0 )
            {
                return invalid();
            }
            continue;
        }

        if ( fields.size() != 7 )
        {
            return invalid();
        }
        MachinePartition partition;
        partition.number = fields[ 0 ].toInt();
        partition.firstSector = sectorCount( fields[ 1 ] );
        partition.lastSector = sectorCount( fields[ 2 ] );
        partition.lengthSectors = sectorCount( fields[ 3 ] );
        if ( partition.number <= 0 || numbers.contains( partition.number ) || partition.firstSector < 0
             || partition.lastSector < partition.firstSector || partition.lastSector >= parsed.totalSectors
             || partition.lengthSectors != partition.lastSector - partition.firstSector + 1 )
        {
            return invalid();
        }
        numbers.insert( partition.number );
        partition.fsType = fields[ 4 ];
        partition.name = fields[ 5 ];
        for ( const auto& flag : fields[ 6 ].split( ',', Qt::SkipEmptyParts ) )
        {
            const auto name = flag.trimmed().toLower();
            if ( !name.isEmpty() )
            {
                partition.flags.append( name );
            }
        }
        parsed.partitions.append( partition );
    }
    if ( parsed.deviceNode.isEmpty() )
    {
        return invalid();
    }
    table = std::move( parsed );
    return true;
}

bool
toSfdiskStyleTableJson( const MachineTable& table,
                        QJsonObject& json,
                        QString* reason,
                        const QHash< QString, QString >& partTypesByNode )
{
    json = {};
    QString label = table.labelType;
    if ( label == "msdos" )
    {
        label = QStringLiteral( "dos" );
    }
    if ( table.deviceNode.isEmpty() || label.isEmpty() || label == "unknown" || label == "loop" )
    {
        return fail( reason,
                     QCoreApplication::translate( "PartedBackend", "parted did not identify a partition table." ) );
    }
    QJsonArray entries;
    for ( const auto& partition : table.partitions )
    {
        const QString path = partitionDevicePath( table.deviceNode, partition.number );
        QJsonObject entry { { "node", path }, { "start", partition.firstSector }, { "size", partition.lengthSectors } };
        if ( partTypesByNode.contains( path ) )
        {
            entry.insert( "type", partTypesByNode.value( path ) );
        }
        entries.append( entry );
    }
    json = { { "label", label }, { "partitions", entries } };
    return true;
}

QString
partedFsHint( FileSystem::Type type )
{
    switch ( type )
    {
    case FileSystem::Ext2:
        return QStringLiteral( "ext2" );
    case FileSystem::Ext3:
        return QStringLiteral( "ext3" );
    case FileSystem::Ext4:
    case FileSystem::F2fs:
    case FileSystem::Jfs:
    case FileSystem::ReiserFS:
    case FileSystem::Nilfs2:
    case FileSystem::Udf:
        return QStringLiteral( "ext4" );
    case FileSystem::Xfs:
        return QStringLiteral( "xfs" );
    case FileSystem::Btrfs:
        return QStringLiteral( "btrfs" );
    case FileSystem::Fat16:
        return QStringLiteral( "fat16" );
    case FileSystem::Fat32:
        return QStringLiteral( "fat32" );
    case FileSystem::Ntfs:
        return QStringLiteral( "ntfs" );
    case FileSystem::LinuxSwap:
        return QStringLiteral( "linux-swap" );
    default:
        return {};
    }
}

QStringList
mapFlagsToParted( PartitionTable::TableType tableType, PartitionTable::Flags flags, QStringList* unsupportedFlags )
{
    if ( unsupportedFlags )
    {
        unsupportedFlags->clear();
    }
    QStringList target;
    auto remaining = flags;
    for ( const auto& mapping : flagMappings )
    {
        if ( !flags.testFlag( mapping.flag ) )
        {
            continue;
        }
        remaining.setFlag( mapping.flag, false );
        if ( const auto* name = flagName( tableType, mapping ) )
        {
            target.append( QString::fromLatin1( name ) );
        }
        else if ( unsupportedFlags )
        {
            unsupportedFlags->append( QString::fromLatin1( mapping.name ) );
        }
    }
    if ( remaining && unsupportedFlags )
    {
        unsupportedFlags->append( QStringLiteral( "0x%1" ).arg( remaining.toInt(), 0, 16 ) );
    }
    return target;
}

QString
partitionDevicePath( const QString& diskNode, int number )
{
    return ( !diskNode.isEmpty() && diskNode.back().isDigit() ? diskNode + 'p' : diskNode ) + QString::number( number );
}

bool
runReadCommand( const QStringList& command, QByteArray& output, QString* reason )
{
    return runCommand( command, 15000, output, reason );
}

bool
settleDevices( QString* reason )
{
    QByteArray output;
    return runCommand( { "udevadm", "settle", "--timeout=10" }, 12000, output, reason );
}

bool
readMachineTable( const QString& diskNode, MachineTable& table, QString* reason )
{
    QByteArray output;
    if ( !runReadCommand( { "parted", "-s", "-m", diskNode, "unit", "s", "print" }, output, reason )
         || !parseMachineOutput( output, table, reason ) )
    {
        return false;
    }
    const QString canonical = QFileInfo( diskNode ).canonicalFilePath();
    if ( canonical.isEmpty() || QFileInfo( table.deviceNode ).canonicalFilePath() != canonical )
    {
        return fail( reason,
                     QCoreApplication::translate( "PartedBackend", "parted returned a different device for %1." )
                         .arg( diskNode ) );
    }
    table.deviceNode = canonical;
    return true;
}

Calamares::JobResult
createPartitionTable( Device* device, PartitionTable::TableType type )
{
    const QString message
        = QCoreApplication::translate( "PartedBackend", "parted could not create the partition table." );
    if ( !device )
    {
        return JobResult::error(
            message, QCoreApplication::translate( "PartedBackend", "The target device is missing." ) );
    }

    QString label;
    switch ( type )
    {
    case PartitionTable::gpt:
        label = QStringLiteral( "gpt" );
        break;
    case PartitionTable::msdos:
        label = QStringLiteral( "msdos" );
        break;
    default:
        return JobResult::error( message,
                                 QCoreApplication::translate(
                                     "PartedBackend", "parted mode supports creating only GPT and MSDOS tables." ) );
    }

    const auto identity = captureExecutionIdentity( device );
    const auto& disk = identity.deviceNode;
    QString reason;
    if ( !validIdentity( identity, reason ) || !validateWholeDiskErase( disk, &reason ) )
    {
        return JobResult::error( message, reason );
    }

    QStringList paths { disk };
    const QString diskName = QFileInfo( QFileInfo( disk ).canonicalFilePath() ).fileName();
    const QDir sys( "/sys/class/block/" + diskName );
    for ( const auto& name : sys.entryList( QDir::Dirs | QDir::NoDotAndDotDot ) )
    {
        if ( QFileInfo::exists( sys.filePath( name + "/partition" ) ) )
        {
            paths.append( "/dev/" + name );
        }
    }
    if ( !verifyUnused( paths, &reason ) || !writeCommand( { "wipefs", "--all", disk }, reason )
         || !writeParted( disk, { "mklabel", label }, reason ) )
    {
        return JobResult::error( message, reason );
    }

    Calamares::Partition::sync();
    if ( !verifyIdentityAfterWrite( device, identity, reason )
         || !verifyEmptyTable(
             disk, type == PartitionTable::gpt ? QStringLiteral( "gpt" ) : QStringLiteral( "dos" ), &reason )
         || !acceptVerifiedState( disk, &reason ) )
    {
        return JobResult::error( message, reason );
    }
    return JobResult::ok();
}

Calamares::JobResult
createPartition( Device* device, Partition* partition )
{
    const QString message = QCoreApplication::translate( "PartedBackend", "parted could not create the partition." );
    if ( !device || !partition )
    {
        return JobResult::error(
            message, QCoreApplication::translate( "PartedBackend", "The target device or partition is missing." ) );
    }

    const auto identity = captureExecutionIdentity( device );
    const auto& disk = identity.deviceNode;
    QString reason;
    if ( !validIdentity( identity, reason ) || !validatePlannedTarget( identity, reason )
         || !verifyUnused( { disk }, &reason ) )
    {
        return JobResult::error( message, reason );
    }

    const auto* plannedTable = device->partitionTable();
    const auto first = partition->firstSector();
    const auto last = partition->lastSector();
    const auto length = partition->length();
    if ( !plannedTable || first < 0 || last < first || last >= identity.logicalSectors )
    {
        return JobResult::error(
            message, QCoreApplication::translate( "PartedBackend", "The planned partition range is invalid." ) );
    }

    const auto tableType = plannedTable->type();
    const bool gpt = tableType == PartitionTable::gpt;
    const auto currentLabel = scannedTable( disk ).value( "label" ).toString();
    if ( ( gpt && currentLabel != "gpt" ) || ( tableType == PartitionTable::msdos && currentLabel != "dos" ) )
    {
        return JobResult::error(
            message,
            QCoreApplication::translate( "PartedBackend", "The partition table does not match the planned type." ) );
    }
    const bool extended = partition->roles().has( PartitionRole::Extended );
    QStringList arguments { "parted", "--script", "--align", "none", disk, "unit", "s", "mkpart" };
    if ( gpt )
    {
        arguments.append( partedNameArgument( QStringLiteral( "" ) ) );
    }
    else if ( tableType == PartitionTable::msdos )
    {
        if ( extended )
        {
            arguments.append( "extended" );
        }
        else if ( partition->roles().has( PartitionRole::Logical ) )
        {
            arguments.append( "logical" );
        }
        else
        {
            arguments.append( "primary" );
        }
    }
    else
    {
        return JobResult::error(
            message,
            QCoreApplication::translate( "PartedBackend",
                                         "parted mode supports creating partitions only on GPT and MSDOS tables." ) );
    }

    if ( gpt
         && std::any_of( partition->label().cbegin(),
                         partition->label().cend(),
                         []( QChar ch ) { return ch.unicode() < 0x20 || ch.unicode() > 0x7e; } ) )
    {
        return JobResult::error(
            message,
            QCoreApplication::translate(
                "PartedBackend",
                "Use printable ASCII for the GPT partition name in parted mode, or switch to sfdisk." ) );
    }

    QStringList activeFlags;
    const auto requestedFlags = partition->activeFlags();
    if ( requestedFlags != PartitionTable::Flag::None && !flagTarget( tableType, requestedFlags, activeFlags, reason ) )
    {
        return JobResult::error( message, reason );
    }
    QString sgdisk;
    const quint64 attributes = partition->attributes();
    if ( gpt && attributes != 0 )
    {
        sgdisk = QStandardPaths::findExecutable( "sgdisk" );
        if ( sgdisk.isEmpty() )
        {
            return JobResult::error(
                message,
                QCoreApplication::translate( "PartedBackend", "sgdisk is required to set GPT partition attributes." ) );
        }
    }

    QString plannedType = partition->type();
    if ( !gpt && !plannedType.isEmpty() )
    {
        // KPMCore stores MSDOS IDs as hexadecimal, whereas parted accepts a
        // base-prefixed value or a decimal number.
        bool ok = false;
        const uint type = plannedType.toUInt( &ok, 16 );
        if ( !ok || type > 0xff )
        {
            return JobResult::error(
                message,
                QCoreApplication::translate( "PartedBackend", "Invalid MSDOS partition type: %1" ).arg( plannedType ) );
        }
        plannedType = QString::number( type, 16 );
    }

    auto& fs = partition->fileSystem();
    const auto fsType = fs.type();
    const QString hint = partedFsHint( fsType );
    if ( !extended && !hint.isEmpty() )
    {
        arguments.append( hint );
    }
    arguments.append( { QString::number( first ) + 's', QString::number( last ) + 's' } );
    if ( !writeCommand( arguments, reason ) )
    {
        return JobResult::error( message, reason );
    }

    Calamares::Partition::sync();
    MachineTable table;
    if ( !settleDevices( &reason ) || !readMachineTable( disk, table, &reason ) )
    {
        return JobResult::error( message, reason );
    }
    const auto* created = findPartition( table, *partition, reason );
    if ( !created )
    {
        return JobResult::error( message, reason );
    }
    const QString number = QString::number( created->number );
    const QString path = partitionDevicePath( table.deviceNode, created->number );
    for ( int attempt = 0; attempt < 50 && !QFileInfo::exists( path ); ++attempt )
    {
        QThread::msleep( 100 );
    }
    if ( !QFileInfo::exists( path ) )
    {
        return JobResult::error(
            message,
            QCoreApplication::translate( "PartedBackend", "The new partition device did not appear: %1" ).arg( path ) );
    }
    if ( !matchesExecutionIdentity( device, identity, &reason ) )
    {
        return JobResult::error( message, reason );
    }

    // KPMCore derives its private partition number from the public path setter.
    partition->setPartitionPath( path );
    if ( partition->number() != created->number )
    {
        return JobResult::error(
            message,
            QCoreApplication::translate( "PartedBackend", "The partition model could not record the number for %1." )
                .arg( path ) );
    }
    partition->setState( Partition::State::None );

    if ( gpt && !partition->label().isEmpty()
         && !writeParted( disk, { "name", number, partedNameArgument( partition->label() ) }, reason ) )
    {
        return JobResult::error( message, reason );
    }
    if ( requestedFlags != PartitionTable::Flag::None && !applyFlags( disk, tableType, *created, activeFlags, reason ) )
    {
        return JobResult::error( message, reason );
    }
    if ( !plannedType.isEmpty()
         && !writeParted( disk, { "type", number, gpt ? plannedType : QStringLiteral( "0x" ) + plannedType }, reason ) )
    {
        return JobResult::error( message, reason );
    }
    if ( !sgdisk.isEmpty() )
    {
        QStringList command { sgdisk };
        for ( int bit = 0; bit < 64; ++bit )
        {
            if ( attributes & ( quint64( 1 ) << bit ) )
            {
                command.append( QStringLiteral( "--attributes=%1:set:%2" ).arg( number ).arg( bit ) );
            }
        }
        command.append( disk );
        if ( !writeCommand( command, reason ) )
        {
            return JobResult::error( message, reason );
        }
    }

    Calamares::Partition::sync();
    if ( !settleDevices( &reason ) || !verifyIdentityAfterWrite( device, identity, reason )
         || !verifyPartition( disk, path, first, length, plannedType, &reason ) || !verifyUnused( { path }, &reason )
         || !acceptVerifiedState( disk, &reason ) )
    {
        return JobResult::error( message, reason );
    }
    if ( gpt )
    {
        QByteArray output;
        if ( !runReadCommand( { "blkid", "-p", "-o", "value", "-s", "PART_ENTRY_UUID", path }, output )
             || output.trimmed().isEmpty() )
        {
            if ( !runReadCommand( { "lsblk", "-no", "PARTUUID", path }, output ) )
            {
                output.clear();
            }
        }
        const QString uuid = QString::fromUtf8( output ).trimmed();
        if ( !uuid.isEmpty() )
        {
            partition->setUUID( uuid );
        }
    }

    if ( fsType == FileSystem::Unformatted || fsType == FileSystem::Unknown || fsType == FileSystem::Extended
         || fsType == FileSystem::Zfs || extended )
    {
        return JobResult::ok();
    }

    Report report( nullptr );
    auto* luks = dynamic_cast< FS::luks* >( &fs );
    const QString label = fs.label();
    const bool createWithLabel = !luks && !label.isEmpty() && fs.supportCreateWithLabel() != FileSystem::cmdSupportNone;
    const bool createdFs = createWithLabel ? fs.createWithLabel( report, path, label ) : fs.create( report, path );
    if ( !createdFs
         || ( !luks && !createWithLabel && !label.isEmpty() && fs.supportSetLabel() != FileSystem::cmdSupportNone
              && !fs.writeLabel( report, path, label ) ) )
    {
        return JobResult::error(
            QCoreApplication::translate( "PartedBackend", "Could not format the new partition: %1" ).arg( path ),
            report.toText() );
    }
    if ( fsType == FileSystem::Xfs )
    {
        writeCommand( { "xfs_admin", "-O", "bigtime=1", path }, reason );
    }

    const QString fsUuid = fs.readUUID( path );
    if ( !fsUuid.isEmpty() )
    {
        fs.setUUID( fsUuid );
    }
    if ( luks && luks->isCryptOpen() && luks->innerFS() && luks->innerFS()->uuid().isEmpty() )
    {
        const QString innerUuid = luks->innerFS()->readUUID( luks->mapperName() );
        if ( !innerUuid.isEmpty() )
        {
            luks->innerFS()->setUUID( innerUuid );
        }
    }

    Calamares::Partition::sync();
    if ( !verifyIdentityAfterWrite( device, identity, reason ) || !acceptVerifiedState( disk, &reason ) )
    {
        return JobResult::error( message, reason );
    }
    return JobResult::ok();
}

Calamares::JobResult
setPartitionFlags( Device* device, Partition* partition, PartitionTable::Flags flags )
{
    const QString message = QCoreApplication::translate( "PartedBackend", "parted could not set the partition flags." );
    if ( !device || !partition )
    {
        return JobResult::error(
            message, QCoreApplication::translate( "PartedBackend", "The target device or partition is missing." ) );
    }

    const auto identity = captureExecutionIdentity( device );
    const auto& disk = identity.deviceNode;
    const auto path = partition->partitionPath();
    const auto first = partition->firstSector();
    const auto length = partition->length();
    QString reason;
    MachineTable table;
    if ( !validIdentity( identity, reason ) || !validatePlannedTarget( identity, reason )
         || !verifyPartition( disk, path, first, length, {}, &reason )
         || !verifyUnused( { disk, path }, &reason, allowedLuksHolders( *partition ) )
         || !readMachineTable( disk, table, &reason ) )
    {
        return JobResult::error( message, reason );
    }

    const auto* actual = findPartition( table, *partition, reason );
    const auto type = tableTypeForLabel( table.labelType );
    QStringList target;
    if ( !actual || !flagTarget( type, flags, target, reason ) || !applyFlags( disk, type, *actual, target, reason ) )
    {
        return JobResult::error( message, reason );
    }

    Calamares::Partition::sync();
    if ( !verifyIdentityAfterWrite( device, identity, reason )
         || !verifyPartition( disk, path, first, length, {}, &reason ) || !acceptVerifiedState( disk, &reason ) )
    {
        return JobResult::error( message, reason );
    }
    partition->setFlags( flags );
    return JobResult::ok();
}

Calamares::JobResult
deletePartition( Device* device, Partition* partition )
{
    const QString message = QCoreApplication::translate( "PartedBackend", "parted could not delete the partition." );
    if ( !device || !partition )
    {
        return JobResult::error(
            message, QCoreApplication::translate( "PartedBackend", "The target device or partition is missing." ) );
    }

    const auto identity = captureExecutionIdentity( device );
    const auto& disk = identity.deviceNode;
    QString reason;
    MachineTable table;
    if ( !validIdentity( identity, reason ) || !validatePlannedTarget( identity, reason )
         || !readMachineTable( disk, table, &reason ) )
    {
        return JobResult::error( message, reason );
    }

    const auto* actual = findPartition( table, *partition, reason );
    if ( !actual )
    {
        return JobResult::error( message, reason );
    }
    if ( table.labelType == "msdos" && actual->number <= 4
         && std::any_of( table.partitions.cbegin(),
                         table.partitions.cend(),
                         [ actual ]( const auto& entry )
                         {
                             return entry.number >= 5 && entry.firstSector >= actual->firstSector
                                 && entry.lastSector <= actual->lastSector;
                         } ) )
    {
        return JobResult::error( message,
                                 QCoreApplication::translate(
                                     "PartedBackend", "The extended partition still contains logical partitions." ) );
    }
    const QString actualPath = partitionDevicePath( table.deviceNode, actual->number );
    if ( !verifyPartition( disk, actualPath, actual->firstSector, actual->lengthSectors, {}, &reason )
         || !verifyUnused( { disk, actualPath }, &reason )
         || !writeParted( disk, { "rm", QString::number( actual->number ) }, reason ) )
    {
        return JobResult::error( message, reason );
    }

    Calamares::Partition::sync();
    if ( !settleDevices( &reason ) || !verifyIdentityAfterWrite( device, identity, reason )
         || !verifyRemovedRange( disk, actual->firstSector, actual->lengthSectors, &reason )
         || !acceptVerifiedState( disk, &reason ) )
    {
        return JobResult::error( message, reason );
    }
    return JobResult::ok();
}

}  // namespace PartedBackend
