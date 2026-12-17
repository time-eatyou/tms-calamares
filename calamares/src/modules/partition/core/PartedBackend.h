/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef CALAMARES_PARTED_BACKEND_H
#define CALAMARES_PARTED_BACKEND_H

#include "Job.h"

#include <QHash>
#include <QJsonObject>
#include <QStringList>

#include <kpmcore/core/partitiontable.h>
#include <kpmcore/fs/filesystem.h>

class Device;
class Partition;

namespace PartedBackend
{

struct MachinePartition
{
    int number = -1;
    qint64 firstSector = -1;
    qint64 lastSector = -1;
    qint64 lengthSectors = -1;
    QString fsType;
    QString name;
    QStringList flags;
};

struct MachineTable
{
    QString deviceNode;
    qint64 totalSectors = -1;
    qint64 logicalSectorSize = -1;
    qint64 physicalSectorSize = -1;
    QString labelType;
    QList< MachinePartition > partitions;
};

bool parseMachineOutput( const QByteArray& output, MachineTable& table, QString* reason = nullptr );
bool toSfdiskStyleTableJson( const MachineTable& table,
                             QJsonObject& json,
                             QString* reason = nullptr,
                             const QHash< QString, QString >& partTypesByNode = {} );
QString partedFsHint( FileSystem::Type type );
QStringList mapFlagsToParted( PartitionTable::TableType tableType,
                              PartitionTable::Flags flags,
                              QStringList* unsupportedFlags = nullptr );
QString partitionDevicePath( const QString& diskNode, int number );
bool readMachineTable( const QString& diskNode, MachineTable& table, QString* reason = nullptr );

// Used by the storage guard for locale-independent read-only probes.
bool runReadCommand( const QStringList& command, QByteArray& output, QString* reason = nullptr );
bool settleDevices( QString* reason = nullptr );

Calamares::JobResult createPartitionTable( Device* device, PartitionTable::TableType type );
Calamares::JobResult createPartition( Device* device, Partition* partition );
Calamares::JobResult setPartitionFlags( Device* device, Partition* partition, PartitionTable::Flags flags );
Calamares::JobResult deletePartition( Device* device, Partition* partition );

}  // namespace PartedBackend

#endif
