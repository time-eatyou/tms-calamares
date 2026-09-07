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
#include <QTextStream>
#include <QStringList>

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
                const QString suffix = candidate.startsWith( deviceName ) ? candidate.mid( deviceName.size() ) : QString();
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

/*
 * The tryX() free functions, below, return an empty QString on
 * failure, or a non-empty QString on success. The string is
 * meant **only** for debugging and is not displayed to the user,
 * which is why no translation is applied.
 *
 * The MessageAndPath class stores a C-style pointer to a character
 * array -- from QT_TRANSLATE_NOOP() -- and a path to substitute into it.
 *
 * When the tryX() functions return an "empty string", it is an
 * empty MessageAndPath which acts like an empty string (in particular,
 * isEmpty() is true).
 */

class MessageAndPath
{
public:
    ///@brief An unsuccessful attempt at something
    MessageAndPath() {}
    ///@brief A success at doing @p thing to @p path
    MessageAndPath( const char* thing, const QString& path )
        : m_message( thing )
        , m_path( path )
    {
    }

    bool isEmpty() const { return !m_message; }

    explicit operator QString() const
    {
        return isEmpty() ? QString() : QCoreApplication::translate( "ClearMountsJob", m_message ).arg( m_path );
    }

private:
    const char* m_message = nullptr;
    QString m_path;
};

STATICTEST inline QDebug&
operator<<( QDebug& s, const MessageAndPath& m )
{
    if ( m.isEmpty() )
    {
        return s;
    }
    return s << QString( m );
}


struct ProcessResult
{
    bool started = false;
    bool timedOut = false;
    int exitCode = -1;
    QString standardOutput;
    QString standardError;
};

static ProcessResult
runReleaseCommand( const QString& program, const QStringList& arguments )
{
    QProcess process;
    process.setProgram( program );
    process.setArguments( arguments );
    cDebug() << "ClearMountsJob command:" << program << arguments;
    process.start();

    ProcessResult result;
    result.started = process.waitForStarted( 1000 );
    if ( !result.started )
    {
        result.standardError = process.errorString();
        cWarning() << "ClearMountsJob failed to start" << program << result.standardError;
        return result;
    }
    if ( !process.waitForFinished( 30000 ) )
    {
        result.timedOut = true;
        process.kill();
        process.waitForFinished( 1000 );
    }
    result.exitCode = process.exitCode();
    result.standardOutput = QString::fromLocal8Bit( process.readAllStandardOutput() ).trimmed();
    result.standardError = QString::fromLocal8Bit( process.readAllStandardError() ).trimmed();
    cDebug() << "ClearMountsJob result:" << program << "exit" << result.exitCode << "stdout"
             << Logger::NoQuote << result.standardOutput << "stderr" << Logger::NoQuote << result.standardError;
    return result;
}

static QString
unescapeMountPath( QString path )
{
    return path.replace( QStringLiteral( "\\040" ), QStringLiteral( " " ) )
        .replace( QStringLiteral( "\\011" ), QStringLiteral( "\t" ) )
        .replace( QStringLiteral( "\\134" ), QStringLiteral( "\\" ) );
}

static bool
sameDevicePath( const QString& left, const QString& right )
{
    if ( left == right )
    {
        return true;
    }
    const QString leftCanonical = QFileInfo( left ).canonicalFilePath();
    const QString rightCanonical = QFileInfo( right ).canonicalFilePath();
    return !leftCanonical.isEmpty() && leftCanonical == rightCanonical;
}

static bool
isPathActive( const QString& path )
{
    QFile mounts( QStringLiteral( "/proc/self/mounts" ) );
    if ( mounts.open( QIODevice::ReadOnly | QIODevice::Text ) )
    {
        while ( !mounts.atEnd() )
        {
            const QStringList fields = QString::fromLocal8Bit( mounts.readLine() ).simplified().split( ' ' );
            if ( !fields.isEmpty() && sameDevicePath( unescapeMountPath( fields.first() ), path ) )
            {
                return true;
            }
        }
    }

    QFile swaps( QStringLiteral( "/proc/swaps" ) );
    if ( swaps.open( QIODevice::ReadOnly | QIODevice::Text ) )
    {
        (void)swaps.readLine();
        while ( !swaps.atEnd() )
        {
            const QStringList fields = QString::fromLocal8Bit( swaps.readLine() ).simplified().split( ' ' );
            if ( !fields.isEmpty() && sameDevicePath( fields.first(), path ) )
            {
                return true;
            }
        }
    }
    return false;
}

static QStringList
holdersForDevice( const QString& path )
{
    QFileInfo info( path );
    QString deviceName = info.fileName();
    if ( info.isSymLink() )
    {
        deviceName = QFileInfo( info.symLinkTarget() ).fileName();
    }
    const QDir holders( QStringLiteral( "/sys/class/block/%1/holders" ).arg( deviceName ) );
    if ( !holders.exists() )
    {
        return {};
    }
    return holders.entryList( QDir::Dirs | QDir::NoDotAndDotDot );
}

///@brief Returns a debug-string if @p partPath could be unmounted or have swap disabled
STATICTEST MessageAndPath
tryUmountDetailed( const QString& partPath, QString* failure )
{
    const ProcessResult umount = runReleaseCommand( QStringLiteral( "umount" ), { partPath } );
    if ( umount.started && !umount.timedOut && umount.exitCode == 0 )
    {
        return { QT_TRANSLATE_NOOP( "ClearMountsJob", "Successfully unmounted %1." ), partPath };
    }

    const ProcessResult swapoff = runReleaseCommand( QStringLiteral( "swapoff" ), { partPath } );
    if ( swapoff.started && !swapoff.timedOut && swapoff.exitCode == 0 )
    {
        return { QT_TRANSLATE_NOOP( "ClearMountsJob", "Successfully disabled swap %1." ), partPath };
    }

    if ( failure )
    {
        *failure = QStringLiteral( "%1: umount exit %2 (%3), swapoff exit %4 (%5)%6" )
                       .arg( partPath )
                       .arg( umount.exitCode )
                       .arg( umount.standardError )
                       .arg( swapoff.exitCode )
                       .arg( swapoff.standardError )
                       .arg( umount.timedOut || swapoff.timedOut ? QStringLiteral( "; timed out" ) : QString() );
    }
    return {};
}

STATICTEST QStringList
stringify( const QList< MessageAndPath >& news )
{
    QStringList l;
    for ( const auto& m : std::as_const( news ) )
    {
        l << QString( m );
    }
    return l;
}

ClearMountsJob::ClearMountsJob( Device* device )
    : Calamares::Job()
    , m_deviceNode( device ? device->deviceNode() : QString() )
{
}

QString
ClearMountsJob::prettyName() const
{
    return tr( "Clear mounts for partitioning operations on %1", "@title" ).arg( m_deviceNode );
}

QString
ClearMountsJob::prettyStatusMessage() const
{
    return tr( "Clearing mounts for partitioning operations on %1…", "@status" ).arg( m_deviceNode );
}

Calamares::JobResult
ClearMountsJob::exec()
{
    if ( m_deviceNode.isEmpty() )
    {
        return Calamares::JobResult::error( tr( "Cannot clear mounts: the target device has no device path." ) );
    }

    // A member disk is owned by the array.  Stopping or rewriting it here can
    // corrupt the array, so the ordinary partitioning path must never touch it.
    const bool knownRaidMember = Calamares::JobQueue::instance() && Calamares::JobQueue::instance()->globalStorage()
        ? PartitionRaid::isSnapshotMember(
            Calamares::JobQueue::instance()->globalStorage()->value( "storageRaidSnapshot" ).toList(), m_deviceNode )
        : false;
    if ( SoftwareRAID::isRaidMember( m_deviceNode ) || SoftwareRAID::isRaidPath( m_deviceNode ) || knownRaidMember )
    {
        const QString detail = QStringLiteral( "Refusing to release or write RAID device %1 in the ordinary "
                                                "partitioning cleanup path." )
                                   .arg( m_deviceNode );
        cWarning() << detail;
        return Calamares::JobResult::error( tr( "Storage device is in use by software RAID." ), detail );
    }

    Q_UNUSED( m_mapperExceptions );
    const QString deviceName = QFileInfo( m_deviceNode ).fileName();
    QStringList candidates = getPartitionsForDevice( deviceName );
    candidates.prepend( m_deviceNode );
    candidates.removeDuplicates();

    QStringList initialHolderFailures;
    for ( const QString& path : std::as_const( candidates ) )
    {
        const QStringList holders = holdersForDevice( path );
        if ( !holders.isEmpty() )
        {
            initialHolderFailures.append( QStringLiteral( "%1 has kernel holders: %2." )
                                              .arg( path, holders.join( QStringLiteral( ", " ) ) ) );
        }
    }
    if ( !initialHolderFailures.isEmpty() )
    {
        const QString detail = initialHolderFailures.join( "\n" );
        cWarning() << "ClearMountsJob blocked before release:" << Logger::DebugList( initialHolderFailures );
        return Calamares::JobResult::error( tr( "Storage device is still in use." ), detail );
    }

    QList< MessageAndPath > goodNews;
    QStringList failures;

    for ( const QString& path : std::as_const( candidates ) )
    {
        // An unused path needs no command.  In particular, do not interpret
        // "not mounted" as a cleanup failure and do not write a new swap
        // signature here; swap creation/reformatting belongs to the plan.
        if ( !isPathActive( path ) )
        {
            continue;
        }

        QString failure;
        const MessageAndPath result = tryUmountDetailed( path, &failure );
        if ( result.isEmpty() )
        {
            failures.append( failure );
        }
        else
        {
            goodNews.append( result );
        }
    }

    // Wait for udev after release attempts, then independently verify the
    // state that the destructive jobs will rely on.
    Calamares::Partition::sync();
    QStringList finalHolderFailures;
    for ( const QString& path : std::as_const( candidates ) )
    {
        const QStringList holders = holdersForDevice( path );
        if ( !holders.isEmpty() )
        {
            finalHolderFailures.append( QStringLiteral( "%1 still has kernel holders: %2." )
                                             .arg( path, holders.join( QStringLiteral( ", " ) ) ) );
        }
    }
    QStringList activePaths;
    for ( const QString& path : std::as_const( candidates ) )
    {
        if ( isPathActive( path ) )
        {
            activePaths.append( path );
        }
    }

    if ( !finalHolderFailures.isEmpty() )
    {
        failures.append( finalHolderFailures );
    }
    if ( !activePaths.isEmpty() )
    {
        failures.append( QStringLiteral( "Target paths remain mounted or swapped on: %1." )
                             .arg( activePaths.join( QStringLiteral( ", " ) ) ) );
    }

    if ( !failures.isEmpty() )
    {
        const QString details = stringify( goodNews ).join( "\n" )
            + ( goodNews.isEmpty() ? QString() : QStringLiteral( "\n" ) ) + failures.join( "\n" );
        cWarning() << "ClearMountsJob blocked the write:" << Logger::DebugList( failures );
        return Calamares::JobResult::error( tr( "Could not safely clear all uses of %1." ).arg( m_deviceNode ),
                                            details );
    }

    Calamares::JobResult ok = Calamares::JobResult::ok();
    ok.setMessage( tr( "Cleared all mounts for %1" ).arg( m_deviceNode ) );
    ok.setDetails( stringify( goodNews ).join( "\n" ) );
    cDebug() << "ClearMountsJob finished. Here's what was done:" << Logger::DebugListT< MessageAndPath >( goodNews );

    return ok;
}
