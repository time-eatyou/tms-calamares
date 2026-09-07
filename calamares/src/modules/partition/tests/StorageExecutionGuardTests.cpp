/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "core/StorageExecutionGuard.h"

#include <QtTest/QtTest>

class StorageExecutionGuardTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void rejectsNullModel();
    void rejectsEmptyProbeTarget();
};

void
StorageExecutionGuardTests::rejectsNullModel()
{
    PartitionStorage::ExecutionIdentity expected;
    expected.deviceNode = QStringLiteral( "/dev/sda" );
    expected.capacity = 1024;
    expected.logicalSectors = 2;
    expected.logicalSectorSize = 512;

    QString reason;
    QVERIFY( !PartitionStorage::matchesExecutionIdentity( nullptr, expected, &reason ) );
    QVERIFY( reason.contains( QStringLiteral( "disappeared" ) ) );
}

void
StorageExecutionGuardTests::rejectsEmptyProbeTarget()
{
    QString details;
    QVERIFY( !PartitionStorage::probeBlockState( QString(), QStringLiteral( "test" ), &details ) );
    QVERIFY( details.contains( QStringLiteral( "empty" ) ) );
}

QTEST_GUILESS_MAIN( StorageExecutionGuardTests )

#include "StorageExecutionGuardTests.moc"
