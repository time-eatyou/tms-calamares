/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PARTITION_STORAGE_EXECUTION_GUARD_H
#define PARTITION_STORAGE_EXECUTION_GUARD_H

#include <QJsonObject>
#include <QMap>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <QtGlobal>

class Device;

namespace PartitionStorage
{

struct ExecutionIdentity
{
    QString deviceNode;
    QString stableId;
    QString deviceNumber;
    qint64 capacity = -1;
    qint64 logicalSectors = -1;
    qint64 logicalSectorSize = -1;
};

// Captured during scanning, before preview operations mutate the model.
bool planReleaseOrder( const QMap< QString, QStringList >& providers,
                       const QStringList& roots,
                       QStringList& order,
                       QString* reason = nullptr );
bool rememberDevice( const Device* device, QString* reason = nullptr );
bool validatePlannedDevice( const QString& node, QString* reason = nullptr );
// A confirmed whole-disk erase may replace any existing partition metadata,
// including metadata which was already damaged when the device was scanned.
// Device identity, geometry and live-media protection are still enforced.
bool validateWholeDiskErase( const QString& node, QString* reason = nullptr );
QJsonObject scannedTable( const QString& node );
bool validateRaidState( const QVariantMap& plan, QString* reason = nullptr );
bool mountDeviceNumbers( const QStringList& fields, QSet< QString >& ids, QString* reason = nullptr );
bool verifyUnused( const QStringList& paths, QString* reason = nullptr, const QStringList& allowedHolders = {} );
bool acceptVerifiedState( const QString& node, QString* reason = nullptr );
bool verifyEmptyTable( const QString& node, const QString& type, QString* reason = nullptr );
bool verifyRemovedRange( const QString& node, qint64 start, qint64 length, QString* reason = nullptr );
bool verifyPartition( const QString& disk,
                      const QString& path,
                      qint64 start,
                      qint64 length,
                      const QString& type,
                      QString* reason = nullptr );
bool parseBlockIdentity( const QByteArray& json, ExecutionIdentity& identity, QString* reason = nullptr );
bool parseSfdiskTable( const QByteArray& output, QJsonObject& table, QString* reason = nullptr );
bool sameIdentity( const ExecutionIdentity& expected, const ExecutionIdentity& actual );
QString canonicalMdUuid( const QString& uuid );

ExecutionIdentity captureExecutionIdentity( const Device* device );
bool matchesExecutionIdentity( const Device* device, const ExecutionIdentity& expected, QString* reason = nullptr );
bool probeBlockState( const QString& deviceNode, const QString& phase, QString* details = nullptr );

}  // namespace PartitionStorage

#endif  // PARTITION_STORAGE_EXECUTION_GUARD_H
