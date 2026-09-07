/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "StorageExecutionGuard.h"

#include "utils/Logger.h"
#include "utils/System.h"

#include <kpmcore/core/device.h>

namespace PartitionStorage
{

ExecutionIdentity
captureExecutionIdentity( const Device* device )
{
    if ( !device )
    {
        return {};
    }
    return { device->deviceNode(), device->capacity(), device->totalLogical(), device->logicalSize() };
}

bool
matchesExecutionIdentity( const Device* device, const ExecutionIdentity& expected, QString* reason )
{
    if ( !device )
    {
        if ( reason )
        {
            *reason = QStringLiteral( "the device model object disappeared" );
        }
        return false;
    }
    const ExecutionIdentity actual = captureExecutionIdentity( device );
    if ( actual.deviceNode != expected.deviceNode || actual.capacity != expected.capacity
         || actual.logicalSectors != expected.logicalSectors || actual.logicalSectorSize != expected.logicalSectorSize )
    {
        if ( reason )
        {
            *reason = QStringLiteral( "expected node=%1 capacity=%2 sectors=%3 sectorSize=%4; got node=%5 capacity=%6 "
                                       "sectors=%7 sectorSize=%8" )
                          .arg( expected.deviceNode )
                          .arg( expected.capacity )
                          .arg( expected.logicalSectors )
                          .arg( expected.logicalSectorSize )
                          .arg( actual.deviceNode )
                          .arg( actual.capacity )
                          .arg( actual.logicalSectors )
                          .arg( actual.logicalSectorSize );
        }
        return false;
    }
    return true;
}

bool
probeBlockState( const QString& deviceNode, const QString& phase, QString* details )
{
    if ( deviceNode.isEmpty() )
    {
        if ( details )
        {
            *details = QStringLiteral( "device path is empty" );
        }
        return false;
    }

    const QStringList command { "lsblk", "--json", "--bytes", "--output",
                                "NAME,PATH,TYPE,PKNAME,MAJ:MIN,SIZE,START,LOG-SEC,PTTYPE,PARTTYPE", deviceNode };
    cDebug() << "Storage state probe" << phase << "command:" << Logger::RedactedCommand( command );
    const auto result = Calamares::System::runCommand( command, std::chrono::seconds( 15 ) );
    cDebug() << "Storage state probe" << phase << "exit" << result.getExitCode() << "output:\n"
             << Logger::NoQuote << result.getOutput();
    if ( result.getExitCode() != 0 && details )
    {
        *details = QStringLiteral( "lsblk probe failed with exit %1: %2" ).arg( result.getExitCode() ).arg( result.getOutput() );
    }
    return result.getExitCode() == 0;
}

}  // namespace PartitionStorage
