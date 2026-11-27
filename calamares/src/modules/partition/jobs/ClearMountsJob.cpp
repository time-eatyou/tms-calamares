/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-FileCopyrightText: 2014-2015 Teo Mrnjavac <teo@kde.org>
 *   SPDX-FileCopyrightText: 2018 Adriaan de Groot <groot@kde.org>
 *   SPDX-FileCopyrightText: 2019 Kevin Kofler <kevin.kofler@chello.at>
 *   SPDX-License-Identifier: GPL-3.0-or-later
 *
 *   Calamares is Free Software: see the License-Identifier above.
 *
 */

#include "ClearMountsJob.h"

#include "core/PartitionInfo.h"
#include "core/RaidProbe.h"
#include "core/StorageExecutionGuard.h"
#include "utils/System.h"
#include <QSet>
#include <algorithm>
#include <functional>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include "GlobalStorage.h"
#include "JobQueue.h"
#include "partition/PartitionIterator.h"
#include "partition/Sync.h"
#include "utils/Logger.h"
#include "utils/String.h"

// KPMcore
#include <kpmcore/core/device.h>
#include <kpmcore/core/partition.h>
#include <kpmcore/core/softwareraid.h>
#include <kpmcore/util/report.h>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QStringList>
#include <QTextStream>

using Calamares::Partition::PartitionIterator;


/** @brief Returns list of partitions on a given @p deviceName
 *
 * The @p deviceName is a (whole-block) device, like "sda", and the partitions
 * returned are then "sdaX". The whole-block device itself is ignored, if
 * present. Partitions are returned with their full /dev/ path (e.g. /dev/sda1).
 *
 * The format for /etc/partitions is, e.g.
 *      major minor #blocks name
 *      8     0     33554422 sda
 *      8     1     33554400 sda1
 */
STATICTEST QStringList
getPartitionsForDevice( const QString& deviceName )
{
    QStringList partitions;

    // A plain string prefix incorrectly treats e.g. sdaa1 as a partition of
    // sda. Prefer the kernel block-device hierarchy, which also handles
    // nvme0n1p1 and mmcblk0p1 correctly.
    const QDir sysfsDevice( QStringLiteral( "/sys/class/block/%1" ).arg( deviceName ) );
    if ( sysfsDevice.exists() )
    {
        for ( const QString& child : sysfsDevice.entryList( QDir::Dirs | QDir::NoDotAndDotDot ) )
        {
            if ( QFile::exists( sysfsDevice.filePath( child + QStringLiteral( "/partition" ) ) ) )
            {
                partitions.append( QStringLiteral( "/dev/" ) + child );
            }
        }
        return partitions;
    }

    QFile dev_partitions( "/proc/partitions" );
    if ( dev_partitions.open( QFile::ReadOnly ) )
    {
        cDebug() << "Reading from" << dev_partitions.fileName() << "looking for" << deviceName;
        QTextStream in( &dev_partitions );
        (void)in.readLine();  // That's the header line, skip it
        while ( !in.atEnd() )
        {
            // The fourth column (index from 0, so index 3) is the name of the device;
            // keep it if it is followed by something.
            QStringList columns = in.readLine().split( ' ', SplitSkipEmptyParts );
            if ( columns.count() >= 4 )
            {
                const QString candidate = columns[ 3 ];
                const QString suffix
                    = candidate.startsWith( deviceName ) ? candidate.mid( deviceName.size() ) : QString();
                const bool numericPartition = !suffix.isEmpty() && suffix.front().isDigit();
                const bool nvmeLikePartition
                    = suffix.size() > 1 && suffix.front() == QLatin1Char( 'p' ) && suffix.at( 1 ).isDigit();
                if ( numericPartition || nvmeLikePartition )
                {
                    partitions.append( QStringLiteral( "/dev/" ) + candidate );
                }
            }
        }
    }
    else
    {
        cDebug() << "Could not open" << dev_partitions.fileName();
    }

    return partitions;
}

namespace
{
QString
unescape( QString path )
{
    return path.replace( "\\040", " " ).replace( "\\011", "\t" ).replace( "\\012", "\n" ).replace( "\\134", "\\" );
}
QString
blockNumber( const QString& path, bool backingFile = false )
{
    struct stat st;
    if ( ::stat( QFile::encodeName( path ).constData(), &st ) != 0 )
    {
        return {};
    }
    if ( !backingFile && !S_ISBLK( st.st_mode ) )
    {
        return {};
    }
    const dev_t id = S_ISBLK( st.st_mode ) ? st.st_rdev : st.st_dev;
    return QStringLiteral( "%1:%2" ).arg( major( id ) ).arg( minor( id ) );
}
bool
command( const QStringList& args, QString& error )
{
    cDebug() << "Storage release:" << Logger::RedactedCommand( args );
    const auto result = Calamares::System::runCommand( args, std::chrono::seconds( 30 ) );
    cDebug() << "Storage release exit" << result.getExitCode() << Logger::NoQuote << result.getOutput();
    if ( result.getExitCode() == 0 )
    {
        return true;
    }
    error = args.join( ' ' ) + ": " + result.getOutput();
    return false;
}
QStringList
relations( const QString& path, const QString& relation )
{
    const QDir dir( "/sys/dev/block/" + blockNumber( path ) + '/' + relation );
    QStringList result;
    for ( const QString& name : dir.entryList( QDir::Dirs | QDir::NoDotAndDotDot ) )
    {
        result.append( "/dev/" + name );
    }
    return result;
}
// Resolve the complete graph before running any release command. A shared
// mapper is releasable only when every provider belongs to this operation.
bool
releaseOrder( const QStringList& roots, QStringList& order, QString& error )
{
    QMap< QString, QStringList > providers;
    QMap< QString, QString > paths;
    QStringList pending = roots, rootIds;
    for ( const auto& root : roots )
    {
        rootIds.append( blockNumber( root ) );
    }
    while ( !pending.isEmpty() )
    {
        const QString path = pending.takeFirst();
        const QString id = blockNumber( path );
        if ( id.isEmpty() )
        {
            error = "Cannot identify " + path;
            return false;
        }
        if ( providers.contains( id ) )
        {
            continue;
        }
        paths.insert( id, path );
        QStringList slaves;
        if ( !rootIds.contains( id ) )
        {
            for ( const auto& slave : relations( path, "slaves" ) )
            {
                slaves.append( blockNumber( slave ) );
            }
        }
        providers.insert( id, slaves );
        pending.append( relations( path, "holders" ) );
    }
    QStringList ids;
    if ( !PartitionStorage::planReleaseOrder( providers, rootIds, ids, &error ) )
    {
        return false;
    }
    for ( const auto& id : ids )
    {
        order.append( paths.value( id ) );
    }
    return true;
}
struct Uses
{
    QStringList mounts;
    QStringList swaps;
};
bool
readUses( const QSet< QString >& ids, Uses& uses, QString& error )
{
    QFile mounts( "/proc/self/mountinfo" ), swaps( "/proc/swaps" );
    if ( !mounts.open( QIODevice::ReadOnly ) || !swaps.open( QIODevice::ReadOnly ) )
    {
        error = "Cannot read mount or swap state";
        return false;
    }
    while ( !mounts.atEnd() )
    {
        const auto fields = QString::fromLocal8Bit( mounts.readLine() ).trimmed().split( ' ' );
        if ( fields.size() < 10 )
        {
            error = "Invalid mountinfo record";
            return false;
        }
        QSet< QString > mountedIds;
        if ( !PartitionStorage::mountDeviceNumbers( fields, mountedIds, &error ) )
        {
            return false;
        }
        if ( !ids.intersects( mountedIds ) )
        {
            continue;
        }
        if ( fields.contains( "btrfs" ) && !( mountedIds - ids ).isEmpty() )
        {
            error = "A mounted Btrfs filesystem uses devices outside the storage plan.";
            return false;
        }
        const QString mount = unescape( fields.at( 4 ) );
        if ( mount == "/" || mount == "/run" || mount.startsWith( "/run/" ) || mount == "/cdrom"
             || mount.startsWith( "/lib/live/" ) )
        {
            error = "Protected live/source mount: " + mount;
            return false;
        }
        uses.mounts.append( mount );
    }
    (void)swaps.readLine();
    while ( !swaps.atEnd() )
    {
        const auto fields = QString::fromLocal8Bit( swaps.readLine() ).simplified().split( ' ' );
        if ( fields.size() < 5 )
        {
            error = "Invalid swap record";
            return false;
        }
        const QString path = unescape( fields.first() );
        const QString id = blockNumber( path, true );
        if ( id.isEmpty() )
        {
            error = "Cannot resolve active swap " + path;
            return false;
        }
        if ( ids.contains( id ) )
        {
            uses.swaps.append( path );
        }
    }
    // A mounted live squashfs can hide its physical source behind a loop.
    const QDir blocks( "/sys/class/block" );
    for ( const auto& name : blocks.entryList( { "loop*" }, QDir::Dirs ) )
    {
        QFile backing( blocks.filePath( name + "/loop/backing_file" ) );
        if ( !backing.exists() )
        {
            continue;
        }
        if ( !backing.open( QIODevice::ReadOnly ) )
        {
            error = "Cannot resolve loop backing file";
            return false;
        }
        const QString path = unescape( QString::fromLocal8Bit( backing.readAll() ).trimmed() );
        if ( path.isEmpty() )
        {
            continue;
        }
        const QString id = blockNumber( path, true );
        if ( id.isEmpty() || ids.contains( id ) )
        {
            error = "Protected or unresolved loop backing file: " + path;
            return false;
        }
    }
    std::sort( uses.mounts.begin(),
               uses.mounts.end(),
               []( const QString& a, const QString& b ) { return a.size() > b.size(); } );
    return true;
}
}  // namespace

ClearMountsJob::ClearMountsJob( Device* device )
    : m_deviceNode( device ? device->deviceNode() : QString() )
{
}
ClearMountsJob::ClearMountsJob( const QString& deviceNode )
    : m_deviceNode( deviceNode )
{
}
QString
ClearMountsJob::prettyName() const
{
    return tr( "Release planned storage uses on %1" ).arg( m_deviceNode );
}
QString
ClearMountsJob::prettyStatusMessage() const
{
    return prettyName();
}
Calamares::JobResult
ClearMountsJob::exec()
{
    QString error;
    const auto failure = [ & ]
    { return Calamares::JobResult::error( tr( "Cannot safely release the planned storage devices." ), error ); };
    const auto validateImsmRelease = [ & ]
    {
        const QString diskNode = m_imsmReleasePlan.value( QStringLiteral( "diskNode" ) ).toString();
        if ( !PartitionStorage::validateWholeDiskErase( diskNode, &error ) )
        {
            return false;
        }
        const auto mdstat = Calamares::System::runCommand( { "cat", "/proc/mdstat" }, std::chrono::seconds( 5 ) );
        const auto metadata = Calamares::System::runCommand(
            { "mdadm", "--examine", "--verbose", "--scan", "--config=partitions" },
            std::chrono::seconds( 30 ) );
        if ( mdstat.getExitCode() != 0 || metadata.getExitCode() != 0 )
        {
            error = QStringLiteral( "Could not re-probe the IMSM topology before releasing storage holders." );
            return false;
        }
        const auto current = PartitionRaid::toVariantList( PartitionRaid::mergeSnapshots(
            PartitionRaid::parseMdstat( mdstat.getOutput() ), PartitionRaid::parseMdadmScan( metadata.getOutput() ) ) );
        const QVariantMap actual = PartitionRaid::singleDiskImsmReleasePlan( current, diskNode, &error );
        if ( actual.isEmpty() )
        {
            return false;
        }
        if ( actual.value( QStringLiteral( "stopNodes" ) ).toStringList()
             != m_imsmReleasePlan.value( QStringLiteral( "stopNodes" ) ).toStringList() )
        {
            error = QStringLiteral( "The IMSM topology changed before storage holders were released." );
            return false;
        }
        return true;
    };
    const auto validateTarget = [ & ]
    {
        return !m_imsmReleasePlan.isEmpty() ? validateImsmRelease()
            : m_wholeDevice ? PartitionStorage::validateWholeDiskErase( m_deviceNode, &error )
                             : PartitionStorage::validatePlannedDevice( m_deviceNode, &error );
    };
    if ( !validateTarget() )
    {
        return failure();
    }
    QStringList roots = m_affectedPaths;
    if ( m_wholeDevice )
    {
        roots = getPartitionsForDevice( QFileInfo( m_deviceNode ).fileName() );
        roots.prepend( m_deviceNode );
    }
    const auto raidPlan = Calamares::JobQueue::instance()->globalStorage()->value( "storageRaidInstallPlan" ).toMap();
    const bool raidRoot = raidPlan.value( "devicePath" ).toString() == m_deviceNode;
    if ( raidRoot )
    {
        if ( !PartitionStorage::validateRaidState( raidPlan, &error ) )
        {
            return failure();
        }
        roots = { m_deviceNode };  // Direct filesystem only; never release its member devices.
    }
    roots.removeDuplicates();
    QStringList order;
    if ( !releaseOrder( roots, order, error ) )
    {
        return failure();
    }
    QSet< QString > ids;
    for ( const auto& path : order )
    {
        const bool authorizedImsmRoot = !m_imsmReleasePlan.isEmpty() && roots.contains( path );
        if ( ( SoftwareRAID::isRaidMember( path ) && !authorizedImsmRoot )
             || ( SoftwareRAID::isRaidPath( path )
                  && !( ( raidRoot && path == m_deviceNode ) || authorizedImsmRoot ) ) )
        {
            error = "RAID writes require a separately verified RAID installation plan: " + path;
            return failure();
        }
        const QString name = QFileInfo( QFileInfo( path ).canonicalFilePath() ).fileName();
        if ( m_mapperExceptions.contains( name ) )
        {
            error = "Protected mapping: " + path;
            return failure();
        }
        ids.insert( blockNumber( path ) );
    }
    Uses uses;
    if ( !readUses( ids, uses, error ) )
    {
        return failure();
    }
    for ( const auto& path : uses.swaps )
    {
        if ( !command( { "swapoff", path }, error ) )
        {
            return failure();
        }
    }
    for ( const auto& mount : uses.mounts )
    {
        if ( !command( { "umount", "--", mount }, error ) )
        {
            return failure();
        }
    }
    for ( const auto& path : order )
    {
        if ( roots.contains( path ) )
        {
            continue;
        }
        const QString sys = "/sys/dev/block/" + blockNumber( path );
        QFile uuidFile( sys + "/dm/uuid" ), nameFile( sys + "/dm/name" );
        if ( !uuidFile.open( QIODevice::ReadOnly ) || !nameFile.open( QIODevice::ReadOnly ) )
        {
            error = "Unsupported storage holder: " + path;
            return failure();
        }
        const QString uuid = QString::fromLocal8Bit( uuidFile.readAll() ).trimmed();
        const QString name = QString::fromLocal8Bit( nameFile.readAll() ).trimmed();
        QStringList args;
        if ( uuid.startsWith( "CRYPT-" ) )
        {
            args = { "cryptsetup", "close", name };
        }
        else if ( uuid.startsWith( "LVM-" ) )
        {
            // sysfs exposes holders by their kernel name (for example dm-0),
            // which lvchange interprets as a volume-group name. Use the
            // device-mapper name so LVM can resolve the logical volume.
            args = { "lvchange", "--activate", "n", "/dev/mapper/" + name };
        }
        else
        {
            error = "Unsupported mapper: " + path;
            return failure();
        }
        if ( !command( args, error ) )
        {
            return failure();
        }
    }
    Uses remaining;
    if ( !readUses( ids, remaining, error ) )
    {
        return failure();
    }
    if ( !remaining.mounts.isEmpty() || !remaining.swaps.isEmpty() )
    {
        error = "Planned devices are still mounted or used as swap";
        return failure();
    }
    for ( const auto& path : roots )
    {
        if ( !relations( path, "holders" ).isEmpty() )
        {
            error = "Storage holders remain: " + path;
            return failure();
        }
    }
    if ( !validateTarget() )
    {
        return failure();
    }
    if ( raidRoot )
    {
        if ( !PartitionStorage::validateRaidState( raidPlan, &error )
             || !command( { "mdadm", "--readwrite", m_deviceNode }, error )
             || !PartitionStorage::validateRaidState( raidPlan, &error ) )
        {
            return failure();
        }
    }
    return Calamares::JobResult::ok();
}
