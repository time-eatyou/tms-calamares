/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "DeviceIdentity.h"

#include <kpmcore/core/device.h>

#include <QDir>
#include <QFile>
#include <QFileInfo>

namespace
{
QString
sysfsParentBlockName( const QString& deviceNode )
{
    const QString name = QFileInfo( deviceNode ).fileName();
    if ( name.isEmpty() )
    {
        return {};
    }

    const QFileInfo sysfsLink( QStringLiteral( "/sys/class/block/%1" ).arg( name ) );
    const QString target = sysfsLink.canonicalFilePath();
    if ( target.isEmpty() )
    {
        return name;
    }

    const QStringList parts = target.split( QLatin1Char( '/' ), Qt::SkipEmptyParts );
    const int blockIndex = parts.indexOf( QStringLiteral( "block" ) );
    if ( blockIndex >= 0 && blockIndex + 1 < parts.size() )
    {
        return parts.at( blockIndex + 1 );
    }
    return name;
}

QString
readSysfsValue( const QString& path )
{
    QFile file( path );
    if ( !file.open( QIODevice::ReadOnly | QIODevice::Text ) )
    {
        return {};
    }
    return QString::fromLocal8Bit( file.readAll() ).trimmed();
}

QString
byIdIdentity( const QString& deviceNode )
{
    const QString canonicalNode = QFileInfo( deviceNode ).canonicalFilePath();
    if ( canonicalNode.isEmpty() )
    {
        return {};
    }

    const QDir byId( QStringLiteral( "/dev/disk/by-id" ) );
    if ( !byId.exists() )
    {
        return {};
    }

    const QStringList entries = byId.entryList( QDir::System | QDir::NoDotAndDotDot, QDir::Name );
    const QStringList preferredPrefixes { QStringLiteral( "wwn-" ), QStringLiteral( "ata-" ),
                                          QStringLiteral( "nvme-" ), QStringLiteral( "scsi-" ) };
    for ( const QString& prefix : preferredPrefixes )
    {
        for ( const QString& entry : entries )
        {
            if ( !entry.startsWith( prefix ) )
            {
                continue;
            }
            const QString candidate = byId.filePath( entry );
            if ( QFileInfo( candidate ).canonicalFilePath() == canonicalNode )
            {
                return QStringLiteral( "by-id:%1" ).arg( entry );
            }
        }
    }
    return {};
}
}  // namespace

namespace PartitionStorage
{

QString
stableIdentityForNode( const QString& deviceNode )
{
    if ( deviceNode.isEmpty() )
    {
        return {};
    }

    const QString parent = sysfsParentBlockName( deviceNode );
    for ( const QString& property : { QStringLiteral( "wwid" ), QStringLiteral( "serial" ) } )
    {
        const QString value = readSysfsValue( QStringLiteral( "/sys/class/block/%1/device/%2" ).arg( parent, property ) );
        if ( !value.isEmpty() )
        {
            return QStringLiteral( "%1:%2" ).arg( property, value );
        }
    }

    if ( const QString byId = byIdIdentity( deviceNode ); !byId.isEmpty() )
    {
        return byId;
    }

    return QStringLiteral( "node:%1" ).arg( deviceNode );
}

QString
stableIdentity( const Device* device )
{
    return device ? stableIdentityForNode( device->deviceNode() ) : QString();
}

}  // namespace PartitionStorage
