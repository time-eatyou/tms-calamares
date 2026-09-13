/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "DeviceIdentity.h"

#include <kpmcore/core/device.h>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QUuid>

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

    if ( QFile::exists( QStringLiteral( "/sys/class/block/%1/partition" ).arg( name ) ) )
    {
        return QFileInfo( target ).dir().dirName();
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
                                          QStringLiteral( "nvme-" ), QStringLiteral( "scsi-" ),
                                          QStringLiteral( "virtio-" ), QStringLiteral( "usb-" ) };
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

QString
byPathEntry( const QString& deviceNode )
{
    const QString canonicalNode = QFileInfo( deviceNode ).canonicalFilePath();
    if ( canonicalNode.isEmpty() )
    {
        return {};
    }

    const QDir byPath( QStringLiteral( "/dev/disk/by-path" ) );
    if ( !byPath.exists() )
    {
        return {};
    }
    for ( const QString& entry : byPath.entryList( QDir::System | QDir::NoDotAndDotDot, QDir::Name ) )
    {
        if ( QFileInfo( byPath.filePath( entry ) ).canonicalFilePath() == canonicalNode )
        {
            return entry;
        }
    }
    return {};
}
}  // namespace

namespace PartitionStorage
{

QString
virtualDiskIdentity( const QString& systemVendor,
                     const QString& productName,
                     const QString& productUuid,
                     const QString& pathEntry )
{
    const QString vendor = systemVendor.trimmed().toLower();
    const QString product = productName.trimmed().toLower();
    const bool virtualMachine = vendor.contains( QStringLiteral( "vmware" ) )
        || vendor.contains( QStringLiteral( "qemu" ) ) || vendor.contains( QStringLiteral( "xen" ) )
        || vendor.contains( QStringLiteral( "parallels" ) )
        || ( vendor.contains( QStringLiteral( "innotek" ) ) && product.contains( QStringLiteral( "virtualbox" ) ) )
        || ( vendor == QStringLiteral( "microsoft corporation" )
             && product.contains( QStringLiteral( "virtual machine" ) ) );
    const QUuid uuid( productUuid.trimmed() );
    if ( !virtualMachine || uuid.isNull() || pathEntry.isEmpty() || pathEntry.contains( '/' ) )
    {
        return {};
    }
    return QStringLiteral( "vm-slot:%1:%2" ).arg( uuid.toString( QUuid::WithoutBraces ).toLower(), pathEntry );
}

QString
stableIdentityForNode( const QString& deviceNode )
{
    if ( deviceNode.isEmpty() )
    {
        return {};
    }

    const QString canonical = QFileInfo( deviceNode ).canonicalFilePath();
    if ( canonical.isEmpty() )
    {
        return {};
    }
    const QString name = QFileInfo( canonical ).fileName();
    const QString mdUuid = readSysfsValue( QStringLiteral( "/sys/class/block/%1/md/uuid" ).arg( name ) );
    if ( !mdUuid.isEmpty() )
    {
        return QStringLiteral( "md:%1" ).arg( mdUuid );
    }
    const QString dmUuid = readSysfsValue( QStringLiteral( "/sys/class/block/%1/dm/uuid" ).arg( name ) );
    if ( !dmUuid.isEmpty() )
    {
        return QStringLiteral( "dm:%1" ).arg( dmUuid );
    }
    const QString parent = sysfsParentBlockName( canonical );
    for ( const QString& property : { QStringLiteral( "wwid" ), QStringLiteral( "serial" ) } )
    {
        QString value = readSysfsValue( QStringLiteral( "/sys/class/block/%1/device/%2" ).arg( parent, property ) );
        if ( value.isEmpty() ) { value = readSysfsValue( QStringLiteral( "/sys/class/block/%1/%2" ).arg( parent, property ) ); }
        if ( !value.isEmpty() )
        {
            return QStringLiteral( "%1:%2" ).arg( property, value );
        }
    }

    if ( const QString byId = byIdIdentity( deviceNode ); !byId.isEmpty() )
    {
        return byId;
    }

    if ( const QString virtualId
         = virtualDiskIdentity( readSysfsValue( QStringLiteral( "/sys/class/dmi/id/sys_vendor" ) ),
                                readSysfsValue( QStringLiteral( "/sys/class/dmi/id/product_name" ) ),
                                readSysfsValue( QStringLiteral( "/sys/class/dmi/id/product_uuid" ) ),
                                byPathEntry( deviceNode ) );
         !virtualId.isEmpty() )
    {
        return virtualId;
    }

    return {};
}

QString
stableIdentity( const Device* device )
{
    return device ? stableIdentityForNode( device->deviceNode() ) : QString();
}

}  // namespace PartitionStorage
