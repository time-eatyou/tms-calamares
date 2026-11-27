/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "core/StorageExecutionGuard.h"
#include "core/DeviceIdentity.h"

#include <QtTest/QtTest>

class StorageExecutionGuardTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void rejectsNullModel();
    void rejectsEmptyProbeTarget();
    void parsesRealGeometry();
    void parsesSfdiskJsonAfterDiagnostic();
    void rejectsInvalidProbe_data();
    void rejectsInvalidProbe();
    void rejectsReusedDeviceNode();
    void identifiesVirtualDiskSlot();
    void ordersSharedDependencies();
    void rejectsForeignProviders();
    void normalizesMdUuidFormats();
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

void
StorageExecutionGuardTests::parsesRealGeometry()
{
    PartitionStorage::ExecutionIdentity actual;
    QVERIFY( PartitionStorage::parseBlockIdentity(
        R"({"blockdevices":[{"path":"/dev/sda","maj:min":"8:0","size":2199023255552,"log-sec":4096}]})", actual ) );
    QCOMPARE( actual.logicalSectors, 536870912LL );
    QCOMPARE( actual.capacity, 2199023255552LL );
}
void
StorageExecutionGuardTests::parsesSfdiskJsonAfterDiagnostic()
{
    const QByteArray output = R"(GPT PMBR size mismatch (234441647 != 233308159) will be corrected by write.
{"partitiontable":{"label":"dos","device":"/dev/sda","sectorsize":512,"partitions":[{"node":"/dev/sda1","type":"ee"}]}}
)";
    QJsonObject table;
    QString reason;
    QVERIFY2( PartitionStorage::parseSfdiskTable( output, table, &reason ), qPrintable( reason ) );
    QCOMPARE( table.value( QStringLiteral( "label" ) ).toString(), QStringLiteral( "dos" ) );
    QCOMPARE( table.value( QStringLiteral( "device" ) ).toString(), QStringLiteral( "/dev/sda" ) );
}
void
StorageExecutionGuardTests::rejectsInvalidProbe_data()
{
    QTest::addColumn< QByteArray >( "json" );
    QTest::newRow( "malformed" ) << QByteArray( "not JSON" );
    QTest::newRow( "empty" ) << QByteArray( R"({"blockdevices":[]})" );
    QTest::newRow( "ambiguous" ) << QByteArray( R"({"blockdevices":[{},{}]})" );
    QTest::newRow( "no geometry" ) << QByteArray( R"({"blockdevices":[{"path":"/dev/sda"}]})" );
    QTest::newRow( "unaligned" ) << QByteArray(
        R"({"blockdevices":[{"path":"/dev/sda","maj:min":"8:0","size":513,"log-sec":512}]})" );
    QTest::newRow( "overflow" ) << QByteArray(
        R"({"blockdevices":[{"path":"/dev/sda","maj:min":"8:0","size":"18446744073709551616","log-sec":512}]})" );
}
void
StorageExecutionGuardTests::rejectsInvalidProbe()
{
    QFETCH( QByteArray, json );
    PartitionStorage::ExecutionIdentity actual;
    QString reason;
    QVERIFY( !PartitionStorage::parseBlockIdentity( json, actual, &reason ) );
    QVERIFY( !reason.isEmpty() );
}
void
StorageExecutionGuardTests::rejectsReusedDeviceNode()
{
    PartitionStorage::ExecutionIdentity expected;
    expected.deviceNode = "/dev/sda";
    expected.deviceNumber = "8:0";
    expected.stableId = "wwid:original";
    expected.capacity = 4096;
    expected.logicalSectorSize = 512;
    expected.logicalSectors = 8;
    auto actual = expected;
    QVERIFY( PartitionStorage::sameIdentity( expected, actual ) );
    actual.stableId = "wwid:replacement";
    QVERIFY( !PartitionStorage::sameIdentity( expected, actual ) );
    actual = expected;
    actual.deviceNumber = "8:16";
    QVERIFY( !PartitionStorage::sameIdentity( expected, actual ) );
    actual = expected;
    actual.capacity *= 2;
    QVERIFY( !PartitionStorage::sameIdentity( expected, actual ) );
    expected.stableId.clear();
    actual = expected;
    QVERIFY( !PartitionStorage::sameIdentity( expected, actual ) );
}

void
StorageExecutionGuardTests::identifiesVirtualDiskSlot()
{
    const QString uuid = QStringLiteral( "564d6f1a-2c3b-4d5e-8f90-112233445566" );
    const QString slot = QStringLiteral( "pci-0000:00:10.0-scsi-0:0:0:0" );
    QCOMPARE( PartitionStorage::virtualDiskIdentity( "VMware, Inc.", "VMware Virtual Platform", uuid, slot ),
              QStringLiteral( "vm-slot:%1:%2" ).arg( uuid, slot ) );
    QVERIFY( PartitionStorage::virtualDiskIdentity( "VMware, Inc.", "VMware Virtual Platform", {}, slot ).isEmpty() );
    QVERIFY( PartitionStorage::virtualDiskIdentity( "Physical Vendor", "Workstation", uuid, slot ).isEmpty() );
    QVERIFY( PartitionStorage::virtualDiskIdentity( "VMware, Inc.", "VMware Virtual Platform", uuid, "../sda" )
                 .isEmpty() );
}

void
StorageExecutionGuardTests::ordersSharedDependencies()
{
    // Two encrypted PVs on authorized partitions feed one LV. Both nesting
    // levels must be resolved before any release, independently of root order.
    QMap< QString, QStringList > graph {
        { "p1", {} }, { "p2", {} }, { "crypt1", { "p1" } }, { "crypt2", { "p2" } }, { "lv", { "crypt1", "crypt2" } }
    };
    QStringList order;
    QVERIFY( PartitionStorage::planReleaseOrder( graph, { "p2", "p1" }, order ) );
    QVERIFY( order.indexOf( "lv" ) < order.indexOf( "crypt1" ) );
    QVERIFY( order.indexOf( "lv" ) < order.indexOf( "crypt2" ) );
    QVERIFY( order.indexOf( "crypt1" ) < order.indexOf( "p1" ) );
    QVERIFY( order.indexOf( "crypt2" ) < order.indexOf( "p2" ) );
}
void
StorageExecutionGuardTests::rejectsForeignProviders()
{
    QMap< QString, QStringList > graph { { "selected", {} }, { "lv", { "selected", "foreign-disk" } } };
    QStringList order;
    QString reason;
    QVERIFY( !PartitionStorage::planReleaseOrder( graph, { "selected" }, order, &reason ) );
    QVERIFY( order.isEmpty() );
    QVERIFY( !reason.isEmpty() );
}

void
StorageExecutionGuardTests::normalizesMdUuidFormats()
{
    const QString mdadm = QStringLiteral( "740f5e51:4fe655a8:39b8acfa:1bc54005" );
    const QString sysfs = QStringLiteral( "740f5e51-4fe6-55a8-39b8-acfa1bc54005" );
    QCOMPARE( PartitionStorage::canonicalMdUuid( mdadm ), PartitionStorage::canonicalMdUuid( sysfs ) );
    QCOMPARE( PartitionStorage::canonicalMdUuid( mdadm ), QStringLiteral( "740f5e514fe655a839b8acfa1bc54005" ) );
    QVERIFY( PartitionStorage::canonicalMdUuid( QStringLiteral( "740f-invalid" ) ).isEmpty() );
}

QTEST_GUILESS_MAIN( StorageExecutionGuardTests )

#include "StorageExecutionGuardTests.moc"
