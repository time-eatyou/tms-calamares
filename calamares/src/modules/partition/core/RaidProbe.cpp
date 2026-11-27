/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "RaidProbe.h"

#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <QVariant>
#include <QVariantMap>

namespace
{
QString
normalizeArrayPath( QString path )
{
    static const QRegularExpression mdAlias( QStringLiteral( R"(^/dev/md/(\d+)$)" ) );
    const auto match = mdAlias.match( path );
    if ( match.hasMatch() )
    {
        return QStringLiteral( "/dev/md" ) + match.captured( 1 );
    }
    return path;
}

QString
devicePathForToken( QString token )
{
    if ( token.contains( QLatin1Char( '=' ) )
         || QRegularExpression( QStringLiteral( R"(^[0-9]+$)" ) ).match( token ).hasMatch() )
    {
        return {};
    }
    const int bracket = token.indexOf( QLatin1Char( '[' ) );
    if ( bracket >= 0 )
    {
        token.truncate( bracket );
    }
    if ( token.isEmpty() || token == QStringLiteral( "bitmap" ) || token == QStringLiteral( "super" ) )
    {
        return {};
    }
    const QString path = token.startsWith( QStringLiteral( "/dev/" ) ) ? token : QStringLiteral( "/dev/" ) + token;
    return normalizeArrayPath( path );
}

void
setSupport( PartitionRaid::ArrayInfo& info )
{
    const bool levelOk = info.level == QStringLiteral( "raid1" );
    const bool metadataOk = info.metadata == QStringLiteral( "1.0" ) || info.metadata == QStringLiteral( "1.1" )
        || info.metadata == QStringLiteral( "1.2" );
    const bool stateOk = info.state == PartitionRaid::ArrayState::Active && info.activeDevices >= 0
        && info.expectedDevices >= 0 && info.activeDevices == info.expectedDevices;

    info.supportedNativeRaid1 = !info.identityConflict && levelOk && metadataOk && stateOk;
    if ( info.identityConflict )
    {
        info.supportReason = QStringLiteral( "array identity metadata conflicts between probes" );
    }
    else if ( info.supportedNativeRaid1 )
    {
        info.supportReason = QStringLiteral( "native RAID1 metadata and a complete active array" );
    }
    else if ( !levelOk )
    {
        info.supportReason = QStringLiteral( "only RAID1 is supported for the first controlled path" );
    }
    else if ( !metadataOk )
    {
        info.supportReason = QStringLiteral( "metadata is not a supported native 1.x layout" );
    }
    else if ( !stateOk )
    {
        info.supportReason = QStringLiteral( "array is inactive, degraded, or still changing state" );
    }
}

void
setAssemblyCandidate( PartitionRaid::ArrayInfo& info )
{
    QString reason;
    if ( info.identityConflict )
    {
        reason = QStringLiteral( "array identity metadata conflicts between probes" );
    }
    else if ( info.state == PartitionRaid::ArrayState::Active )
    {
        reason = QStringLiteral( "array is already active" );
    }
    else if ( info.state == PartitionRaid::ArrayState::Degraded || info.state == PartitionRaid::ArrayState::Resync
              || info.state == PartitionRaid::ArrayState::Recovery || info.state == PartitionRaid::ArrayState::Reshape )
    {
        reason = QStringLiteral( "array is degraded or still changing state" );
    }
    else if ( info.devicePath.isEmpty() || info.uuid.isEmpty() )
    {
        reason = QStringLiteral( "array path and UUID are both required" );
    }
    else if ( info.level != QStringLiteral( "raid1" ) )
    {
        reason = QStringLiteral( "only RAID1 is allowed for controlled assembly" );
    }
    else if ( info.metadata != QStringLiteral( "1.0" ) && info.metadata != QStringLiteral( "1.1" )
              && info.metadata != QStringLiteral( "1.2" ) )
    {
        reason = QStringLiteral( "only native metadata 1.0, 1.1, or 1.2 is allowed" );
    }
    else if ( info.members.size() < 2 )
    {
        reason = QStringLiteral( "at least two explicit member devices are required" );
    }
    else if ( info.expectedDevices < 2 || info.expectedDevices != info.members.size() )
    {
        reason = QStringLiteral( "the explicit member count does not match array metadata" );
    }
    else
    {
        QSet< QString > members;
        for ( const QString& member : info.members )
        {
            if ( !member.startsWith( QStringLiteral( "/dev/" ) ) || member == info.devicePath
                 || member.startsWith( QStringLiteral( "/dev/md" ) )
                 || member.startsWith( QStringLiteral( "/dev/dm-" ) )
                 || member.startsWith( QStringLiteral( "/dev/loop" ) )
                 || member.startsWith( QStringLiteral( "/dev/zram" ) ) )
            {
                reason = QStringLiteral( "members must be distinct physical or partition block devices" );
                break;
            }
            members.insert( member );
        }
        if ( reason.isEmpty() && members.size() != info.members.size() )
        {
            reason = QStringLiteral( "member devices are duplicated" );
        }
    }

    info.readOnlyAssemblyCandidate = reason.isEmpty();
    info.assemblyReason = info.readOnlyAssemblyCandidate ? QStringLiteral( "complete explicit native RAID1 candidate" )
                                                          : reason;
}

PartitionRaid::ArrayInfo*
findMatch( QList< PartitionRaid::ArrayInfo >& arrays, const PartitionRaid::ArrayInfo& needle )
{
    for ( auto& candidate : arrays )
    {
        if ( ( !needle.uuid.isEmpty() && candidate.uuid == needle.uuid )
             || ( !needle.devicePath.isEmpty() && candidate.devicePath == needle.devicePath ) )
        {
            return &candidate;
        }
    }
    return nullptr;
}

void
mergeOne( PartitionRaid::ArrayInfo& target, const PartitionRaid::ArrayInfo& source )
{
    if ( target.devicePath.isEmpty() )
    {
        target.devicePath = source.devicePath;
    }
    if ( target.uuid.isEmpty() )
    {
        target.uuid = source.uuid;
    }
    if ( target.name.isEmpty() )
    {
        target.name = source.name;
    }
    if ( target.level.isEmpty() )
    {
        target.level = source.level;
    }
    if ( target.metadata.isEmpty() )
    {
        target.metadata = source.metadata;
    }
    if ( target.stateText.isEmpty() )
    {
        target.stateText = source.stateText;
    }
    if ( target.activeDevices < 0 )
    {
        target.activeDevices = source.activeDevices;
    }
    if ( target.expectedDevices < 0 )
    {
        target.expectedDevices = source.expectedDevices;
    }
    if ( target.state == PartitionRaid::ArrayState::Unknown )
    {
        target.state = source.state;
    }
    for ( const auto& member : source.members )
    {
        if ( !target.members.contains( member ) )
        {
            target.members.append( member );
        }
    }
    if ( !target.uuid.isEmpty() && !source.uuid.isEmpty() && target.uuid != source.uuid )
    {
        target.identityConflict = true;
    }
    if ( !target.level.isEmpty() && !source.level.isEmpty() && target.level != source.level )
    {
        target.identityConflict = true;
    }
    if ( !target.metadata.isEmpty() && !source.metadata.isEmpty() && target.metadata != source.metadata )
    {
        target.identityConflict = true;
    }
    setSupport( target );
    setAssemblyCandidate( target );
}
}  // namespace

namespace PartitionRaid
{

QString
stateName( ArrayState state )
{
    switch ( state )
    {
    case ArrayState::Active:
        return QStringLiteral( "active" );
    case ArrayState::Degraded:
        return QStringLiteral( "degraded" );
    case ArrayState::Resync:
        return QStringLiteral( "resync" );
    case ArrayState::Recovery:
        return QStringLiteral( "recovery" );
    case ArrayState::Reshape:
        return QStringLiteral( "reshape" );
    case ArrayState::Inactive:
        return QStringLiteral( "inactive" );
    case ArrayState::Unknown:
        return QStringLiteral( "unknown" );
    }
    return QStringLiteral( "unknown" );
}

QList< ArrayInfo >
parseMdstat( const QString& contents )
{
    QList< ArrayInfo > result;
    ArrayInfo* current = nullptr;
    const QRegularExpression header(
        QStringLiteral( R"(^\s*(\S+)\s+:\s+(active|inactive|auto-read-only)\s+(?:\((?:auto-)?read-only\)\s+)?(\S+)(?:\s+(.*))?$)" ),
        QRegularExpression::CaseInsensitiveOption );
    const QRegularExpression count( QStringLiteral( R"(\[(\d+)/(\d+)\])" ) );
    const QRegularExpression metadata( QStringLiteral( R"(\bsuper\s+([^\s]+))" ),
                                       QRegularExpression::CaseInsensitiveOption );
    const QRegularExpression degraded( QStringLiteral( R"(\[[^\]]*_+[^\]]*\])" ) );

    for ( const QString& line : contents.split( QLatin1Char( '\n' ) ) )
    {
        const auto match = header.match( line );
        if ( match.hasMatch() )
        {
            result.append( ArrayInfo {} );
            current = &result.last();
            current->devicePath = normalizeArrayPath( QStringLiteral( "/dev/" ) + match.captured( 1 ) );
            current->stateText = match.captured( 2 ).toLower();
            current->level = match.captured( 3 );
            current->state = current->stateText == QStringLiteral( "inactive" )
                || current->stateText == QStringLiteral( "auto-read-only" )
                ? ArrayState::Inactive
                : ArrayState::Active;

            QString memberTokens = match.captured( 4 );
            if ( !current->level.startsWith( "raid" ) && current->level != "linear" )
            {
                memberTokens.prepend( current->level + ' ' );
                current->level.clear();
            }
            for ( const QString& token : memberTokens.split( QLatin1Char( ' ' ), Qt::SkipEmptyParts ) )
            {
                const QString member = devicePathForToken( token );
                if ( !member.isEmpty() && !current->members.contains( member ) )
                {
                    current->members.append( member );
                }
            }
            setSupport( *current );
            continue;
        }

        if ( !current )
        {
            continue;
        }
        const auto countMatch = count.match( line );
        if ( countMatch.hasMatch() )
        {
            current->expectedDevices = countMatch.captured( 1 ).toInt();
            current->activeDevices = countMatch.captured( 2 ).toInt();
        }
        const auto metadataMatch = metadata.match( line );
        if ( metadataMatch.hasMatch() )
        {
            current->metadata = metadataMatch.captured( 1 );
        }
        if ( line.contains( QStringLiteral( "resync" ), Qt::CaseInsensitive ) )
        {
            current->state = ArrayState::Resync;
        }
        else if ( line.contains( QStringLiteral( "recovery" ), Qt::CaseInsensitive ) )
        {
            current->state = ArrayState::Recovery;
        }
        else if ( line.contains( QStringLiteral( "reshape" ), Qt::CaseInsensitive ) )
        {
            current->state = ArrayState::Reshape;
        }
        else if ( line.contains( degraded ) )
        {
            current->state = ArrayState::Degraded;
        }
        setSupport( *current );
        setAssemblyCandidate( *current );
    }
    for ( auto& info : result )
    {
        setSupport( info );
        setAssemblyCandidate( info );
    }
    return result;
}

QList< ArrayInfo >
parseMdadmScan( const QString& contents )
{
    QList< ArrayInfo > result;
    const QRegularExpression keyValue( QStringLiteral( R"(([\w-]+)=((?:"[^"]*")|(?:[^\s]+)))" ) );

    QStringList records;
    for ( const QString& line : contents.split( QLatin1Char( '\n' ) ) )
    {
        const QString trimmed = line.trimmed();
        if ( trimmed.startsWith( "ARRAY " ) ) { records.append( trimmed ); }
        else if ( !records.isEmpty() && !line.isEmpty() && line.front().isSpace() && trimmed.contains( '=' ) )
        { records.last().append( ' ' + trimmed ); }
    }
    for ( const QString& trimmed : records )
    {
        ArrayInfo info;
        const QStringList words = trimmed.split( QLatin1Char( ' ' ), Qt::SkipEmptyParts );
        if ( words.size() > 1 )
        {
            info.devicePath = normalizeArrayPath( words.at( 1 ) );
        }
        auto iterator = keyValue.globalMatch( trimmed );
        while ( iterator.hasNext() )
        {
            const auto match = iterator.next();
            QString value = match.captured( 2 );
            if ( value.startsWith( QLatin1Char( '"' ) ) && value.endsWith( QLatin1Char( '"' ) ) )
            {
                value = value.mid( 1, value.size() - 2 );
            }
            const QString key = match.captured( 1 );
            if ( key == QStringLiteral( "UUID" ) )
            {
                info.uuid = value;
            }
            else if ( key == QStringLiteral( "name" ) )
            {
                info.name = value;
            }
            else if ( key == QStringLiteral( "metadata" ) )
            {
                info.metadata = value;
            }
            else if ( key == QStringLiteral( "level" ) )
            {
                info.level = value;
            }
            else if ( key == QStringLiteral( "num-devices" ) )
            {
                bool valid;
                const int count = value.toInt( &valid );
                info.expectedDevices = valid ? count : -1;
            }
            else if ( key == QStringLiteral( "devices" ) )
            {
                for ( const QString& member : value.split( QLatin1Char( ',' ), Qt::SkipEmptyParts ) )
                {
                    const QString path = devicePathForToken( member );
                    if ( !path.isEmpty() && !info.members.contains( path ) )
                    {
                        info.members.append( path );
                    }
                }
            }
        }
        info.state = ArrayState::Unknown;
        info.stateText = QStringLiteral( "metadata-only" );
        setSupport( info );
        setAssemblyCandidate( info );
        result.append( info );
    }
    return result;
}

QList< ArrayInfo >
mergeSnapshots( const QList< ArrayInfo >& status, const QList< ArrayInfo >& metadata )
{
    QList< ArrayInfo > result = status;
    for ( auto& info : result )
    {
        setSupport( info );
        setAssemblyCandidate( info );
    }
    for ( const auto& info : metadata )
    {
        if ( auto* existing = findMatch( result, info ) )
        {
            mergeOne( *existing, info );
        }
        else
        {
            result.append( info );
        }
    }
    for ( auto& info : result )
    {
        setSupport( info );
        setAssemblyCandidate( info );
    }
    return result;
}

QVariantList
toVariantList( const QList< ArrayInfo >& arrays )
{
    QVariantList result;
    for ( const auto& info : arrays )
    {
        QVariantMap value;
        value.insert( QStringLiteral( "devicePath" ), info.devicePath );
        value.insert( QStringLiteral( "uuid" ), info.uuid );
        value.insert( QStringLiteral( "name" ), info.name );
        value.insert( QStringLiteral( "level" ), info.level );
        value.insert( QStringLiteral( "metadata" ), info.metadata );
        value.insert( QStringLiteral( "state" ), stateName( info.state ) );
        value.insert( QStringLiteral( "stateText" ), info.stateText );
        value.insert( QStringLiteral( "members" ), info.members );
        value.insert( QStringLiteral( "activeDevices" ), info.activeDevices );
        value.insert( QStringLiteral( "expectedDevices" ), info.expectedDevices );
        value.insert( QStringLiteral( "supportedNativeRaid1" ), info.supportedNativeRaid1 );
        value.insert( QStringLiteral( "identityConflict" ), info.identityConflict );
        value.insert( QStringLiteral( "readOnlyAssemblyCandidate" ), info.readOnlyAssemblyCandidate );
        value.insert( QStringLiteral( "supportReason" ), info.supportReason );
        value.insert( QStringLiteral( "assemblyReason" ), info.assemblyReason );
        result.append( value );
    }
    return result;
}

bool
isReadOnlyAssemblyCandidate( const ArrayInfo& array, QString* reason )
{
    if ( reason )
    {
        *reason = array.assemblyReason;
    }
    return array.readOnlyAssemblyCandidate;
}

bool
isSnapshotMember( const QVariantList& snapshot, const QString& devicePath )
{
    for ( const QVariant& entry : snapshot )
    {
        const QVariantMap value = entry.toMap();
        if ( value.value( QStringLiteral( "members" ) ).toStringList().contains( devicePath ) )
        {
            return true;
        }
    }
    return false;
}

QVariantMap
singleDiskImsmReleasePlan( const QVariantList& snapshot, const QString& diskNode, QString* reason )
{
    const auto fail = [ reason ]( const QString& message )
    {
        if ( reason )
        {
            *reason = message;
        }
        return QVariantMap {};
    };
    if ( !diskNode.startsWith( QStringLiteral( "/dev/" ) ) || diskNode.startsWith( QStringLiteral( "/dev/md" ) )
         || diskNode.startsWith( QStringLiteral( "/dev/dm-" ) )
         || diskNode.startsWith( QStringLiteral( "/dev/loop" ) ) )
    {
        return fail( QStringLiteral( "The IMSM release target is not a physical disk." ) );
    }

    QVariantMap container;
    QVariantMap volume;
    int touchedKernelArrays = 0;
    for ( const QVariant& entry : snapshot )
    {
        const QVariantMap array = entry.toMap();
        if ( !array.value( QStringLiteral( "members" ) ).toStringList().contains( diskNode ) )
        {
            continue;
        }
        const QString path = array.value( QStringLiteral( "devicePath" ) ).toString();
        // mdadm emits metadata-only IMSM records without a kernel device path.
        // They supplement /proc/mdstat but must not be treated as extra arrays.
        static const QRegularExpression kernelMd( QStringLiteral( R"(^/dev/md\d+$)" ) );
        if ( !kernelMd.match( path ).hasMatch() )
        {
            continue;
        }
        ++touchedKernelArrays;
        const QStringList members = array.value( QStringLiteral( "members" ) ).toStringList();
        if ( members != QStringList { diskNode } || array.value( QStringLiteral( "identityConflict" ) ).toBool() )
        {
            return fail( QStringLiteral( "The IMSM array does not have exactly one verified visible member." ) );
        }
        const QString metadata = array.value( QStringLiteral( "metadata" ) ).toString();
        if ( metadata == QStringLiteral( "external:imsm" )
             && array.value( QStringLiteral( "state" ) ).toString() == QStringLiteral( "inactive" )
             && array.value( QStringLiteral( "level" ) ).toString().isEmpty() )
        {
            if ( !container.isEmpty() )
            {
                return fail( QStringLiteral( "More than one IMSM container uses the selected disk." ) );
            }
            container = array;
        }
        else if ( array.value( QStringLiteral( "level" ) ).toString() == QStringLiteral( "raid1" )
                  && array.value( QStringLiteral( "state" ) ).toString() == QStringLiteral( "degraded" )
                  && array.value( QStringLiteral( "activeDevices" ) ).toInt() == 1
                  && array.value( QStringLiteral( "expectedDevices" ) ).toInt() == 2 )
        {
            if ( !volume.isEmpty() )
            {
                return fail( QStringLiteral( "More than one IMSM volume uses the selected disk." ) );
            }
            volume = array;
        }
        else
        {
            return fail( QStringLiteral( "The selected disk belongs to an unsupported IMSM layout." ) );
        }
    }
    if ( touchedKernelArrays != 2 || container.isEmpty() || volume.isEmpty() )
    {
        return fail( QStringLiteral( "A single degraded RAID1 volume and its inactive IMSM container are required." ) );
    }

    const QString containerNode = container.value( QStringLiteral( "devicePath" ) ).toString();
    const QString containerName = QFileInfo( containerNode ).fileName();
    const QString volumeMetadata = volume.value( QStringLiteral( "metadata" ) ).toString();
    const QRegularExpression externalVolume(
        QStringLiteral( R"(^external:/%1/\d+$)" ).arg( QRegularExpression::escape( containerName ) ) );
    if ( !externalVolume.match( volumeMetadata ).hasMatch() )
    {
        return fail( QStringLiteral( "The external RAID1 volume does not reference the IMSM container." ) );
    }

    QVariantMap plan;
    plan.insert( QStringLiteral( "imsmSingleDiskRelease" ), true );
    plan.insert( QStringLiteral( "diskNode" ), diskNode );
    plan.insert( QStringLiteral( "devicePath" ), volume.value( QStringLiteral( "devicePath" ) ) );
    plan.insert( QStringLiteral( "releaseNode" ), volume.value( QStringLiteral( "devicePath" ) ) );
    plan.insert( QStringLiteral( "containerNode" ), containerNode );
    plan.insert( QStringLiteral( "stopNodes" ),
                 QStringList { volume.value( QStringLiteral( "devicePath" ) ).toString(), containerNode } );
    plan.insert( QStringLiteral( "members" ), QStringList { diskNode } );
    return plan;
}

}  // namespace PartitionRaid
