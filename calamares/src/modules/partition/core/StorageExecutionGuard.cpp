/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "StorageExecutionGuard.h"
#include "DeviceIdentity.h"
#include "PartedBackend.h"
#include "utils/Logger.h"
#include "utils/System.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMutex>
#include <QMutexLocker>
#include <QSet>
#include <QThread>
#include <functional>
#include <kpmcore/core/device.h>
#include <limits>
#include <sys/stat.h>
#include <sys/sysmacros.h>

namespace PartitionStorage
{
namespace
{
struct Snapshot
{
    ExecutionIdentity identity;
    QJsonObject table;
    QVariantMap members;
    bool valid = false;
};
QMutex mutex;
QHash< QString, Snapshot > snapshots;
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
readIdentity( const QString& node, ExecutionIdentity& identity, QString* reason )
{
    QByteArray output;
    if ( !PartedBackend::runReadCommand(
             { "lsblk", "--json", "--bytes", "--nodeps", "--output", "PATH,MAJ:MIN,SIZE,LOG-SEC,PTTYPE", node },
             output, reason )
         || !parseBlockIdentity( output, identity, reason ) )
    {
        return false;
    }
    identity.deviceNode = node;
    identity.stableId = stableIdentityForNode( node );
    if ( identity.stableId.isEmpty() )
    {
        return fail( reason, "No unique persistent device identity for " + node );
    }
    return true;
}
bool
isExtendedMsdos( const QString& label, const QString& type )
{
    if ( label != "dos" && label != "msdos" )
    {
        return false;
    }
    bool ok = false;
    const uint id = type.toUInt( &ok, 16 );
    return ok && ( id == 0x05 || id == 0x0f || id == 0x85 );
}

qint64
extendedKernelSize( qint64 length, qint64 logicalSectorSize )
{
    // Linux exposes only a small placeholder for an MSDOS extended partition.
    const qint64 sectorRatio = logicalSectorSize / 512;
    return qMin( length * sectorRatio, qMax< qint64 >( 2, sectorRatio ) );
}

bool
readPartedTable( const QString& node, Snapshot& state, QString* reason )
{
    PartedBackend::MachineTable table;
    QByteArray output;
    if ( !PartedBackend::readMachineTable( node, table, reason ) )
    {
        return false;
    }
    if ( table.totalSectors != state.identity.logicalSectors || table.logicalSectorSize != state.identity.logicalSectorSize )
    {
        return fail( reason, QCoreApplication::translate( "PartedBackend", "parted reported different disk geometry for %1." ).arg( node ) );
    }
    if ( !PartedBackend::runReadCommand(
             { "lsblk", "--json", "--bytes", "--list", "--output", "PATH,START,SIZE,PARTTYPE", node }, output, reason ) )
    {
        return false;
    }
    const auto devices = QJsonDocument::fromJson( output ).object().value( "blockdevices" );
    if ( !devices.isArray() || devices.toArray().isEmpty() )
    {
        return fail( reason, QCoreApplication::translate( "PartedBackend", "lsblk did not return valid partition data for %1." ).arg( node ) );
    }

    QHash< QString, QJsonObject > byPath;
    for ( const auto& entry : devices.toArray() )
    {
        const auto info = entry.toObject();
        byPath.insert( info.value( "path" ).toString(), info );
    }
    QHash< QString, QString > types;
    for ( const auto& partition : table.partitions )
    {
        const QString path = PartedBackend::partitionDevicePath( table.deviceNode, partition.number );
        const auto info = byPath.value( path );
        QString type = info.value( "parttype" ).toString();
        bool startOk = false;
        bool sizeOk = false;
        const auto start = info.value( "start" ).toVariant().toLongLong( &startOk );
        const auto size = info.value( "size" ).toVariant().toLongLong( &sizeOk );
        const auto sectorSize = table.logicalSectorSize;
        const auto expectedSize = isExtendedMsdos( table.labelType, type )
            ? extendedKernelSize( partition.lengthSectors, sectorSize ) * 512
            : partition.lengthSectors * sectorSize;
        if ( type.isEmpty() || !startOk || !sizeOk || sectorSize % 512
             || start != partition.firstSector * ( sectorSize / 512 ) || size != expectedSize )
        {
            return fail( reason,
                         QCoreApplication::translate( "PartedBackend", "Cannot verify the geometry and type of %1 with lsblk." ).arg( path ) );
        }
        if ( table.labelType == "msdos" )
        {
            bool typeOk = false;
            const uint id = type.toUInt( &typeOk, 16 );
            if ( !typeOk || id > 0xff )
            {
                return fail( reason, QCoreApplication::translate( "PartedBackend", "lsblk returned an invalid MSDOS type for %1." ).arg( path ) );
            }
            type = QString::number( id, 16 );
        }
        types.insert( path, type );
    }
    return PartedBackend::toSfdiskStyleTableJson( table, state.table, reason, types );
}

bool
readState( const QString& node, Snapshot& state, QString* reason )
{
    if ( !readIdentity( node, state.identity, reason ) )
    {
        return false;
    }
    const auto table = Calamares::System::runCommand( { "sfdisk", "--json", node }, std::chrono::seconds( 15 ) );
    QString sfdiskError;
    if ( table.getExitCode() != 0 || !parseSfdiskTable( table.getOutput().toUtf8(), state.table, &sfdiskError ) )
    {
        // lsblk may still contain an old udev PTTYPE. Prove table presence
        // independently before asking parted to interpret the disk.
        QByteArray output;
        if ( !PartedBackend::runReadCommand( { "wipefs", "--json", "--no-act", node }, output, reason ) )
        {
            return false;
        }
        const auto signatures = QJsonDocument::fromJson( output ).object().value( "signatures" );
        if ( !signatures.isArray() )
        {
            return fail( reason, "Cannot verify partition-table absence on " + node );
        }
        for ( const auto& signature : signatures.toArray() )
        {
            const QString type = signature.toObject().value( "type" ).toString().toLower();
            if ( type == "gpt" || type == "dos" || type == "pmbr" || type == "bsd" || type == "mac" )
            {
                cWarning() << "sfdisk could not read" << node << "exit code" << table.getExitCode()
                           << sfdiskError << table.getOutput() << "Trying read-only parted probe.";
                QString partedError;
                if ( !readPartedTable( node, state, &partedError ) )
                {
                    return fail( reason,
                                 QCoreApplication::translate( "PartedBackend", "Neither sfdisk nor parted could read the partition table on %1." )
                                     .arg( node ) + '\n' + partedError );
                }
                break;
            }
        }
    }
    if ( state.identity.stableId.startsWith( "md:" ) )
    {
        const QDir slaves( "/sys/class/block/" + QFileInfo( QFileInfo( node ).canonicalFilePath() ).fileName()
                           + "/slaves" );
        for ( const auto& name : slaves.entryList( QDir::Dirs | QDir::NoDotAndDotDot ) )
        {
            const QString identity = stableIdentityForNode( "/dev/" + name );
            if ( identity.isEmpty() )
            {
                return fail( reason, "Cannot identify RAID member " + name );
            }
            state.members.insert( name, identity );
        }
    }
    state.valid = true;
    return true;
}
}  // namespace

bool
planReleaseOrder( const QMap< QString, QStringList >& providers,
                  const QStringList& roots,
                  QStringList& order,
                  QString* reason )
{
    order.clear();
    QSet< QString > allowed( roots.cbegin(), roots.cend() );
    bool changed;
    do
    {
        changed = false;
        for ( auto it = providers.cbegin(); it != providers.cend(); ++it )
        {
            if ( allowed.contains( it.key() ) || it->isEmpty() )
            {
                continue;
            }
            bool covered = true;
            for ( const auto& provider : it.value() )
            {
                covered = covered && allowed.contains( provider );
            }
            if ( covered )
            {
                allowed.insert( it.key() );
                changed = true;
            }
        }
    } while ( changed );
    if ( allowed.size() != providers.size() )
    {
        return fail( reason, "Shared or cyclic storage dependencies extend outside the confirmed operation." );
    }
    QSet< QString > visiting, done;
    std::function< bool( const QString& ) > visit = [ & ]( const QString& node )
    {
        if ( done.contains( node ) )
        {
            return true;
        }
        if ( visiting.contains( node ) )
        {
            return false;
        }
        visiting.insert( node );
        for ( auto it = providers.cbegin(); it != providers.cend(); ++it )
        {
            if ( it->contains( node ) && !visit( it.key() ) )
            {
                return false;
            }
        }
        visiting.remove( node );
        done.insert( node );
        order.append( node );
        return true;
    };
    order.clear();
    for ( const auto& root : roots )
    {
        if ( !visit( root ) )
        {
            order.clear();
            return fail( reason, "Cyclic storage dependency." );
        }
    }
    return true;
}

bool
parseBlockIdentity( const QByteArray& json, ExecutionIdentity& identity, QString* reason )
{
    QJsonParseError error;
    const auto doc = QJsonDocument::fromJson( json, &error );
    const auto devices = doc.object().value( "blockdevices" ).toArray();
    if ( error.error != QJsonParseError::NoError || devices.size() != 1 || !devices.first().isObject() )
    {
        return fail( reason, "Expected exactly one block device in the probe." );
    }
    const auto object = devices.first().toObject();
    identity.deviceNode = object.value( "path" ).toString();
    identity.deviceNumber = object.value( "maj:min" ).toString();
    identity.capacity = object.value( "size" ).toVariant().toLongLong();
    identity.logicalSectorSize = object.value( "log-sec" ).toVariant().toLongLong();
    if ( identity.deviceNode.isEmpty() || identity.deviceNumber.isEmpty() || identity.capacity <= 0
         || identity.logicalSectorSize <= 0 || identity.capacity % identity.logicalSectorSize )
    {
        return fail( reason, "The block probe has missing or inconsistent geometry." );
    }
    identity.logicalSectors = identity.capacity / identity.logicalSectorSize;
    return true;
}

bool
parseSfdiskTable( const QByteArray& output, QJsonObject& table, QString* reason )
{
    table = {};
    // util-linux writes diagnostics such as a PMBR size mismatch before the
    // requested JSON. Calamares' command wrapper combines that diagnostic with
    // stdout, so isolate the complete JSON object instead of rejecting a table
    // which sfdisk did successfully describe.
    const qsizetype first = output.indexOf( '{' );
    const qsizetype last = output.lastIndexOf( '}' );
    if ( first < 0 || last < first )
    {
        return fail( reason, "The partition-table probe did not return JSON." );
    }
    QJsonParseError error;
    const auto document = QJsonDocument::fromJson( output.mid( first, last - first + 1 ), &error );
    if ( error.error != QJsonParseError::NoError
         || !document.object().value( "partitiontable" ).isObject() )
    {
        return fail( reason, "The partition-table probe returned invalid JSON." );
    }
    const auto parsed = document.object().value( "partitiontable" ).toObject();
    const auto partitions = parsed.value( "partitions" );
    if ( parsed.value( "label" ).toString().isEmpty() || ( !partitions.isUndefined() && !partitions.isArray() ) )
    {
        return fail( reason, QCoreApplication::translate( "PartedBackend", "The partition-table probe returned an invalid table." ) );
    }
    table = parsed;
    return true;
}

bool
sameIdentity( const ExecutionIdentity& expected, const ExecutionIdentity& actual )
{
    return !expected.stableId.isEmpty() && expected.stableId == actual.stableId
        && expected.deviceNode == actual.deviceNode && expected.deviceNumber == actual.deviceNumber
        && expected.capacity == actual.capacity && expected.logicalSectors == actual.logicalSectors
        && expected.logicalSectorSize == actual.logicalSectorSize;
}

ExecutionIdentity
captureExecutionIdentity( const Device* device )
{
    if ( !device )
    {
        return {};
    }
    QMutexLocker locker( &mutex );
    return snapshots.value( device->deviceNode() ).identity;
}

bool
rememberDevice( const Device* device, QString* reason )
{
    if ( !device )
    {
        return fail( reason, "The device disappeared." );
    }
    Snapshot snapshot;
    const bool ok = readState( device->deviceNode(), snapshot, reason )
        && snapshot.identity.capacity == device->capacity()
        && snapshot.identity.logicalSectors == device->totalLogical()
        && snapshot.identity.logicalSectorSize == device->logicalSize();
    snapshot.valid = ok;
    QMutexLocker locker( &mutex );
    snapshots.insert( device->deviceNode(), snapshot );
    return ok;
}

bool
matchesExecutionIdentity( const Device* device, const ExecutionIdentity& expected, QString* reason )
{
    if ( !device )
    {
        return fail( reason, "The device model disappeared." );
    }
    Snapshot actual;
    return readState( device->deviceNode(), actual, reason )
        && ( sameIdentity( expected, actual.identity ) || fail( reason, "The physical device identity changed." ) );
}

static bool
verifyNotLiveDevice( const QString& node, QString* reason )
{
    struct stat target;
    if ( ::stat( QFile::encodeName( node ).constData(), &target ) != 0 || !S_ISBLK( target.st_mode ) )
    {
        return fail( reason, "Cannot identify the target block device." );
    }
    const QString targetId = QStringLiteral( "%1:%2" ).arg( major( target.st_rdev ) ).arg( minor( target.st_rdev ) );
    QSet< QString > protectedIds;
    std::function< void( const QString& ) > protect = [ & ]( const QString& id )
    {
        if ( id.isEmpty() || protectedIds.contains( id ) )
        {
            return;
        }
        protectedIds.insert( id );
        const QString sys = "/sys/dev/block/" + id;
        for ( const auto& slave : QDir( sys + "/slaves" ).entryList( QDir::Dirs | QDir::NoDotAndDotDot ) )
        {
            QFile dev( sys + "/slaves/" + slave + "/dev" );
            if ( dev.open( QIODevice::ReadOnly ) )
            {
                protect( QString::fromLocal8Bit( dev.readAll() ).trimmed() );
            }
        }
        if ( QFile::exists( sys + "/partition" ) )
        {
            QFile parent( QFileInfo( QFileInfo( sys ).canonicalFilePath() ).dir().filePath( "dev" ) );
            if ( parent.open( QIODevice::ReadOnly ) )
            {
                protect( QString::fromLocal8Bit( parent.readAll() ).trimmed() );
            }
        }
    };
    QFile mounts( "/proc/self/mountinfo" );
    if ( !mounts.open( QIODevice::ReadOnly ) )
    {
        return fail( reason, "Cannot identify protected live mounts." );
    }
    while ( !mounts.atEnd() )
    {
        const auto fields = QString::fromLocal8Bit( mounts.readLine() ).trimmed().split( ' ' );
        if ( fields.size() < 10 )
        {
            return fail( reason, "Invalid live mount record." );
        }
        const QString mount = fields.at( 4 );
        if ( mount != "/" && mount != "/run" && !mount.startsWith( "/run/" ) && mount != "/cdrom"
             && !mount.startsWith( "/lib/live/" ) )
        {
            continue;
        }
        QSet< QString > ids;
        if ( !mountDeviceNumbers( fields, ids, reason ) )
        {
            return false;
        }
        for ( const auto& id : ids )
        {
            protect( id );
        }
    }
    // Loop-backed installation sources may live outside conventional live mount paths.
    for ( const auto& loop : QDir( "/sys/class/block" ).entryList( { "loop*" }, QDir::Dirs ) )
    {
        QFile backing( "/sys/class/block/" + loop + "/loop/backing_file" );
        if ( !backing.exists() )
        {
            continue;
        }
        if ( !backing.open( QIODevice::ReadOnly ) )
        {
            return fail( reason, "Cannot inspect a loop backing file." );
        }
        QString path = QString::fromLocal8Bit( backing.readAll() ).trimmed();
        path.replace( "\\040", " " ).replace( "\\134", "\\" );
        if ( path.isEmpty() )
        {
            continue;
        }
        struct stat st;
        if ( ::stat( QFile::encodeName( path ).constData(), &st ) != 0 )
        {
            return fail( reason, "Cannot identify a loop backing filesystem." );
        }
        protect( QStringLiteral( "%1:%2" ).arg( major( st.st_dev ) ).arg( minor( st.st_dev ) ) );
    }
    if ( protectedIds.contains( targetId ) )
    {
        return fail( reason, "The target is part of the protected live/source chain." );
    }
    return true;
}

bool
validatePlannedDevice( const QString& node, QString* reason )
{
    Snapshot expected;
    {
        QMutexLocker locker( &mutex );
        expected = snapshots.value( node );
        for ( auto it = snapshots.cbegin(); it != snapshots.cend(); ++it )
        {
            if ( it.key() != node && it->valid && it->identity.stableId == expected.identity.stableId )
            {
                return fail( reason, "Conflicting persistent device identities." );
            }
        }
    }
    if ( !expected.valid )
    {
        return fail( reason, "No verified scan baseline for " + node );
    }
    Snapshot actual;
    if ( !readState( node, actual, reason ) || !verifyNotLiveDevice( node, reason ) )
    {
        return false;
    }
    if ( !sameIdentity( expected.identity, actual.identity ) )
    {
        return fail( reason, "Device identity or geometry changed since the storage plan was created: " + node );
    }
    if ( expected.members != actual.members )
    {
        return fail( reason, "RAID membership changed since scanning." );
    }
    if ( expected.table != actual.table )
    {
        return fail( reason, "Partition table changed outside the confirmed storage plan: " + node );
    }
    return true;
}

bool
validateWholeDiskErase( const QString& node, QString* reason )
{
    ExecutionIdentity expected;
    {
        QMutexLocker locker( &mutex );
        expected = snapshots.value( node ).identity;
        for ( auto it = snapshots.cbegin(); it != snapshots.cend(); ++it )
        {
            if ( it.key() != node && !it->identity.stableId.isEmpty()
                 && it->identity.stableId == expected.stableId )
            {
                return fail( reason, "Conflicting persistent device identities." );
            }
        }
    }
    if ( expected.deviceNode.isEmpty() || expected.stableId.isEmpty() || expected.capacity <= 0
         || expected.logicalSectors <= 0 || expected.logicalSectorSize <= 0 )
    {
        return fail( reason, "No verified device identity for whole-disk erase: " + node );
    }
    ExecutionIdentity actual;
    if ( !readIdentity( node, actual, reason ) || !verifyNotLiveDevice( node, reason ) )
    {
        return false;
    }
    if ( !sameIdentity( expected, actual ) )
    {
        return fail( reason, "Device identity or geometry changed since whole-disk erase was confirmed: " + node );
    }
    return true;
}

bool
acceptVerifiedState( const QString& node, QString* reason )
{
    Snapshot actual;
    if ( !readState( node, actual, reason ) )
    {
        return false;
    }
    QMutexLocker locker( &mutex );
    auto it = snapshots.find( node );
    if ( it == snapshots.end() || !sameIdentity( it->identity, actual.identity ) || it->members != actual.members )
    {
        return fail( reason, "Device identity changed after writing; do not retry." );
    }
    it->table = actual.table;
    it->valid = true;
    return true;
}

bool
probeBlockState( const QString& node, const QString& phase, QString* reason )
{
    if ( node.isEmpty() )
    {
        return fail( reason, "device path is empty" );
    }
    Snapshot actual;
    const bool ok = readState( node, actual, reason );
    cDebug() << "Storage probe" << phase << node << "valid:" << ok;
    return ok;
}

QJsonObject
scannedTable( const QString& node )
{
    QMutexLocker locker( &mutex );
    return snapshots.value( node ).table;
}

bool
validateRaidState( const QVariantMap& plan, QString* reason )
{
    const QString node = plan.value( "devicePath" ).toString();
    const QString sys = "/sys/class/block/" + QFileInfo( QFileInfo( node ).canonicalFilePath() ).fileName();
    const auto read = []( const QString& path )
    {
        QFile file( path );
        return file.open( QIODevice::ReadOnly ) ? QString::fromLocal8Bit( file.readAll() ).trimmed() : QString();
    };
    const QString state = read( sys + "/md/array_state" );
    const QString metadata = read( sys + "/md/metadata_version" );
    const QString expectedUuid = canonicalMdUuid( plan.value( "uuid" ).toString() );
    const QString actualUuid = canonicalMdUuid( read( sys + "/md/uuid" ) );
    if ( node.isEmpty() || expectedUuid.isEmpty() || actualUuid != expectedUuid )
    {
        return fail( reason, "RAID1 UUID changed or could not be verified." );
    }
    if ( read( sys + "/md/level" ) != "raid1" )
    {
        return fail( reason, "The selected array is no longer RAID1." );
    }
    if ( metadata != "1.0" && metadata != "1.1" && metadata != "1.2" )
    {
        return fail( reason, "The RAID1 metadata format is unsupported." );
    }
    if ( read( sys + "/md/degraded" ) != "0" )
    {
        return fail( reason, "The RAID1 array became degraded." );
    }
    if ( read( sys + "/md/sync_action" ) != "idle" )
    {
        return fail( reason, "The RAID1 array is synchronizing or reshaping." );
    }
    if ( state != "clean" && state != "active" && state != "readonly" && state != "read-auto" )
    {
        return fail( reason, "The RAID1 array state is not safe for the confirmed operation: " + state );
    }
    const auto members = plan.value( "memberIdentities" ).toMap();
    QStringList actualMembers;
    for ( const auto& name : QDir( sys + "/slaves" ).entryList( QDir::Dirs | QDir::NoDotAndDotDot ) )
    {
        actualMembers.append( "/dev/" + name );
    }
    if ( members.size() < 2 || members.size() != actualMembers.size()
         || read( sys + "/md/raid_disks" ).toInt() != members.size() )
    {
        return fail( reason, "The RAID1 member set changed." );
    }
    for ( auto it = members.cbegin(); it != members.cend(); ++it )
    {
        struct stat memberStat;
        const QByteArray memberPath = QFile::encodeName( it.key() );
        const QString memberSys = "/sys/class/block/" + QFileInfo( it.key() ).fileName();
        if ( !actualMembers.contains( it.key() ) || it.value().toString().isEmpty()
             || stableIdentityForNode( it.key() ) != it.value().toString()
             || ::stat( memberPath.constData(), &memberStat ) != 0 || !S_ISBLK( memberStat.st_mode )
             || QFileInfo( memberSys ).canonicalFilePath().isEmpty() )
        {
            return fail( reason, "A RAID1 member changed or is unsupported: " + it.key() );
        }
    }
    return true;
}

QString
canonicalMdUuid( const QString& uuid )
{
    QString result;
    result.reserve( 32 );
    for ( const QChar character : uuid.trimmed().toLower() )
    {
        if ( character.isDigit() || ( character >= QLatin1Char( 'a' ) && character <= QLatin1Char( 'f' ) ) )
        {
            result.append( character );
        }
        else if ( character != QLatin1Char( ':' ) && character != QLatin1Char( '-' ) )
        {
            return {};
        }
    }
    return result.size() == 32 ? result : QString();
}

bool
mountDeviceNumbers( const QStringList& fields, QSet< QString >& ids, QString* reason )
{
    const int separator = fields.indexOf( "-" );
    if ( fields.size() < 10 || separator < 6 || separator + 3 >= fields.size() )
    {
        return fail( reason, "Invalid mountinfo record." );
    }
    ids.insert( fields.at( 2 ) );
    const QString source = fields.at( separator + 2 );
    struct stat st;
    if ( ::stat( QFile::encodeName( source ).constData(), &st ) == 0 && S_ISBLK( st.st_mode ) )
    {
        ids.insert( QStringLiteral( "%1:%2" ).arg( major( st.st_rdev ) ).arg( minor( st.st_rdev ) ) );
    }
    if ( fields.at( separator + 1 ) == "btrfs" )
    {
        QByteArray uuid;
        if ( !PartedBackend::runReadCommand(
                 { "blkid", "--probe", "--output", "value", "--match-tag", "UUID", source }, uuid, reason ) )
        {
            return false;
        }
        const QDir devices( "/sys/fs/btrfs/" + QString::fromUtf8( uuid ).trimmed() + "/devices" );
        if ( !devices.exists() )
        {
            return fail( reason, "Cannot resolve mounted Btrfs members." );
        }
        ids.remove( fields.at( 2 ) );  // Btrfs mount IDs are synthetic, not physical block devices.
        for ( const auto& name : devices.entryList( QDir::Dirs | QDir::NoDotAndDotDot ) )
        {
            QFile dev( devices.filePath( name + "/dev" ) );
            if ( !dev.open( QIODevice::ReadOnly ) )
            {
                return fail( reason, "Cannot resolve a Btrfs device." );
            }
            ids.insert( QString::fromLocal8Bit( dev.readAll() ).trimmed() );
        }
    }
    return true;
}

bool
verifyUnused( const QStringList& paths, QString* reason, const QStringList& allowedHolders )
{
    QSet< QString > allowedNames;
    for ( const auto& path : allowedHolders )
    {
        const QString canonical = QFileInfo( path ).canonicalFilePath();
        if ( canonical.isEmpty() )
        {
            return fail( reason, "An authorized mapper disappeared." );
        }
        allowedNames.insert( QFileInfo( canonical ).fileName() );
    }
    QSet< QString > ids;
    for ( const auto& path : paths + allowedHolders )
    {
        struct stat st;
        if ( ::stat( QFile::encodeName( path ).constData(), &st ) != 0 || !S_ISBLK( st.st_mode ) )
        {
            return fail( reason, "Cannot identify the write target: " + path );
        }
        const QString id = QStringLiteral( "%1:%2" ).arg( major( st.st_rdev ) ).arg( minor( st.st_rdev ) );
        ids.insert( id );
        const QDir holders( "/sys/dev/block/" + id + "/holders" );
        const auto names = holders.entryList( QDir::Dirs | QDir::NoDotAndDotDot );
        const QSet< QString > actualNames( names.cbegin(), names.cend() );
        if ( !holders.exists() || !( actualNames - allowedNames ).isEmpty() )
        {
            return fail( reason, "The write target has holders or cannot be probed: " + path );
        }
    }
    QFile mounts( "/proc/self/mountinfo" ), swaps( "/proc/swaps" );
    if ( !mounts.open( QIODevice::ReadOnly ) || !swaps.open( QIODevice::ReadOnly ) )
    {
        return fail( reason, "Cannot recheck mount and swap state before writing." );
    }
    while ( !mounts.atEnd() )
    {
        const auto fields = QString::fromLocal8Bit( mounts.readLine() ).trimmed().split( ' ' );
        QSet< QString > mountedIds;
        if ( !mountDeviceNumbers( fields, mountedIds, reason ) || ids.intersects( mountedIds ) )
        {
            return fail( reason, "A write target was mounted again, or mount state is invalid." );
        }
    }
    (void)swaps.readLine();
    while ( !swaps.atEnd() )
    {
        const auto fields = QString::fromLocal8Bit( swaps.readLine() ).simplified().split( ' ' );
        QString path = fields.first();
        path.replace( "\\040", " " ).replace( "\\134", "\\" );
        struct stat st;
        if ( ::stat( QFile::encodeName( path ).constData(), &st ) != 0 )
        {
            return fail( reason, "Cannot resolve active swap before writing." );
        }
        const dev_t dev = S_ISBLK( st.st_mode ) ? st.st_rdev : st.st_dev;
        if ( ids.contains( QStringLiteral( "%1:%2" ).arg( major( dev ) ).arg( minor( dev ) ) ) )
        {
            return fail( reason, "A write target is in use as swap." );
        }
    }
    return true;
}

bool
verifyEmptyTable( const QString& node, const QString& type, QString* reason )
{
    Snapshot state;
    if ( !readState( node, state, reason ) )
    {
        return false;
    }
    if ( state.table.value( "label" ).toString() != type || !state.table.value( "partitions" ).toArray().isEmpty() )
    {
        return fail( reason, "The new partition table does not match the plan." );
    }
    const QString diskName = QFileInfo( QFileInfo( node ).canonicalFilePath() ).fileName();
    const QDir sys( "/sys/class/block/" + diskName );
    auto partitionNodes = [ & ]
    {
        QStringList nodes;
        for ( const QString& name : sys.entryList( QDir::Dirs | QDir::NoDotAndDotDot ) )
        {
            if ( QFile::exists( sys.filePath( name + "/partition" ) ) )
            {
                nodes.append( "/dev/" + name );
            }
        }
        return nodes;
    };
    QStringList remaining = partitionNodes();
    if ( remaining.isEmpty() )
    {
        return true;
    }

    // Some devices update the on-disk table before the kernel removes the old
    // partition devices. Request another reread, settle udev, and allow a
    // bounded grace period before treating the stale nodes as a hard failure.
    const auto reread
        = Calamares::System::runCommand( { "blockdev", "--rereadpt", node }, std::chrono::seconds( 15 ) );
    QString settleError;
    const bool settled = PartedBackend::settleDevices( &settleError );
    for ( int attempt = 0; attempt < 50 && !remaining.isEmpty(); ++attempt )
    {
        QThread::msleep( 100 );
        remaining = partitionNodes();
    }
    if ( !remaining.isEmpty() )
    {
        QString detail = "Old kernel partition nodes remain after creating the table: " + remaining.join( ", " );
        if ( reread.getExitCode() != 0 )
        {
            detail += ". blockdev --rereadpt failed: " + reread.getOutput().trimmed();
        }
        if ( !settled )
        {
            detail += '\n' + settleError;
        }
        return fail( reason, detail );
    }
    return true;
}

bool
verifyRemovedRange( const QString& node, qint64 start, qint64 length, QString* reason )
{
    Snapshot state;
    if ( !readState( node, state, reason ) )
    {
        return false;
    }
    for ( const auto& entry : state.table.value( "partitions" ).toArray() )
    {
        const auto partition = entry.toObject();
        if ( partition.value( "start" ).toVariant().toLongLong() == start
             && partition.value( "size" ).toVariant().toLongLong() == length )
        {
            return fail( reason, "The deleted partition range remains on disk." );
        }
    }
    // Reject stale kernel nodes, even when the table itself was updated.
    const auto previous = scannedTable( node );
    const auto sectorSize = state.identity.logicalSectorSize;
    if ( start < 0 || length <= 0 || start >= state.identity.logicalSectors
         || length > state.identity.logicalSectors - start || sectorSize % 512 )
    {
        return fail( reason, "Partition geometry is outside the device." );
    }
    const auto sectorRatio = sectorSize / 512;
    qint64 kernelLength = length * sectorRatio;
    for ( const auto& entry : previous.value( "partitions" ).toArray() )
    {
        const auto p = entry.toObject();
        if ( p.value( "start" ).toVariant().toLongLong() == start
             && p.value( "size" ).toVariant().toLongLong() == length
             && isExtendedMsdos( previous.value( "label" ).toString(), p.value( "type" ).toString() ) )
        {
            kernelLength = extendedKernelSize( length, sectorSize );
            break;
        }
    }
    const QString diskName = QFileInfo( QFileInfo( node ).canonicalFilePath() ).fileName();
    const QDir sys( "/sys/class/block/" + diskName );
    for ( const auto& name : sys.entryList( QDir::Dirs | QDir::NoDotAndDotDot ) )
    {
        if ( !QFile::exists( sys.filePath( name + "/partition" ) ) )
        {
            continue;
        }
        QFile first( sys.filePath( name + "/start" ) ), size( sys.filePath( name + "/size" ) );
        if ( !first.open( QIODevice::ReadOnly ) || !size.open( QIODevice::ReadOnly ) )
        {
            return fail( reason, "Cannot verify kernel state after partition deletion." );
        }
        if ( first.readAll().trimmed().toLongLong() == start * sectorRatio
             && size.readAll().trimmed().toLongLong() == kernelLength )
        {
            return fail( reason, "The deleted partition still exists in the kernel." );
        }
    }
    return true;
}

bool
verifyPartition( const QString& disk,
                 const QString& path,
                 qint64 start,
                 qint64 length,
                 const QString& type,
                 QString* reason )
{
    Snapshot state;
    if ( !readState( disk, state, reason ) )
    {
        return false;
    }
    if ( start < 0 || length <= 0 || start >= state.identity.logicalSectors
         || length > state.identity.logicalSectors - start || state.identity.logicalSectorSize % 512 )
    {
        return fail( reason, "Partition geometry is outside the device." );
    }
    if ( QFileInfo( disk ).canonicalFilePath() == QFileInfo( path ).canonicalFilePath()
         && state.identity.stableId.startsWith( "md:" ) && state.table.isEmpty() && start == 0
         && length == state.identity.logicalSectors )
    {
        return true;
    }  // An already validated direct filesystem on the array, not a nested partition.
    const auto entries = state.table.value( "partitions" ).toArray();
    for ( const auto& entry : entries )
    {
        const auto p = entry.toObject();
        if ( p.value( "node" ).toString() != path )
        {
            continue;
        }
        if ( p.value( "start" ).toVariant().toLongLong() != start
             || p.value( "size" ).toVariant().toLongLong() != length
             || ( !type.isEmpty() && p.value( "type" ).toString().compare( type, Qt::CaseInsensitive ) != 0 ) )
        {
            return fail( reason, "Partition range or type differs from the plan: " + path );
        }
        struct stat st;
        if ( ::stat( QFile::encodeName( path ).constData(), &st ) != 0 || !S_ISBLK( st.st_mode ) )
        {
            return fail( reason, "The expected block partition node is missing: " + path );
        }
        const QString sys
            = QStringLiteral( "/sys/dev/block/%1:%2" ).arg( major( st.st_rdev ) ).arg( minor( st.st_rdev ) );
        QFile first( sys + "/start" ), size( sys + "/size" );
        // Kernel partition geometry is always expressed in 512-byte sectors.
        const auto sectorSize = state.identity.logicalSectorSize;
        const auto kernelLength = isExtendedMsdos( state.table.value( "label" ).toString(), p.value( "type" ).toString() )
            ? extendedKernelSize( length, sectorSize )
            : length * ( sectorSize / 512 );
        if ( !first.open( QIODevice::ReadOnly ) || !size.open( QIODevice::ReadOnly )
             || first.readAll().trimmed().toLongLong() != start * ( state.identity.logicalSectorSize / 512 )
             || size.readAll().trimmed().toLongLong() != kernelLength
             || QFileInfo( QFileInfo( sys ).canonicalFilePath() ).absolutePath()
                 != QFileInfo( "/sys/class/block/" + QFileInfo( QFileInfo( disk ).canonicalFilePath() ).fileName() ).canonicalFilePath() )
        {
            return fail( reason, "Kernel partition node does not match the on-disk partition: " + path );
        }
        return true;
    }
    return fail( reason, "The expected partition is absent from the disk table: " + path );
}
}  // namespace PartitionStorage
