/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "core/PartedBackend.h"
#include "core/PartitionTool.h"
#include "jobs/ResizePartitionJob.h"

#include <QJsonArray>
#include <QtTest/QtTest>

#include <kpmcore/core/diskdevice.h>
#include <kpmcore/core/partition.h>
#include <kpmcore/fs/ext4.h>

using namespace PartedBackend;

namespace
{
const QByteArray gptHeader = "BYT;\n/dev/nvme0n1:131072s:nvme:512:4096:gpt:Test disk:;\n";
const QByteArray dosHeader = "BYT;\n/dev/sdb:131072s:scsi:512:512:msdos::;\n";
}  // namespace

class PartedBackendTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void parseGpt();
    void parseMsdos();
    void parseEmpty();
    void rejectMalformed_data();
    void rejectMalformed();
    void fsHints();
    void flags();
    void devicePaths_data();
    void devicePaths();
    void rejectMissingWriteTargets();
    void resizeRejected();
};

void
PartedBackendTests::parseGpt()
{
    const auto output = gptHeader
        + "1:2048s:4095s:2048s:fat32:EFI\\: system:boot, esp;\n"
          "3:8192s:16383s:8192s:ext4:Data\\\\backup; A:;\n";
    MachineTable table;
    QString reason;
    QVERIFY2( parseMachineOutput( output, table, &reason ), qPrintable( reason ) );
    QCOMPARE( table.deviceNode, "/dev/nvme0n1" );
    QCOMPARE( table.totalSectors, 131072 );
    QCOMPARE( table.logicalSectorSize, 512 );
    QCOMPARE( table.physicalSectorSize, 4096 );
    QCOMPARE( table.labelType, "gpt" );
    QCOMPARE( table.partitions.size(), 2 );
    const auto& efi = table.partitions.first();
    QCOMPARE( efi.number, 1 );
    QCOMPARE( efi.firstSector, 2048 );
    QCOMPARE( efi.lastSector, 4095 );
    QCOMPARE( efi.lengthSectors, 2048 );
    QCOMPARE( efi.fsType, "fat32" );
    QCOMPARE( efi.name, "EFI: system" );
    QCOMPARE( efi.flags, ( QStringList { "boot", "esp" } ) );
    QCOMPARE( table.partitions.last().name, "Data\\backup; A" );

    const QString guid = "c12a7328-f81f-11d2-ba4b-00a0c93ec93b";
    QJsonObject json;
    QVERIFY( toSfdiskStyleTableJson( table, json, &reason, { { "/dev/nvme0n1p1", guid } } ) );
    QCOMPARE( json.value( "label" ).toString(), "gpt" );
    const auto partitions = json.value( "partitions" ).toArray();
    QCOMPARE( partitions.size(), 2 );
    const auto entry = partitions.first().toObject();
    QCOMPARE( entry.value( "node" ).toString(), "/dev/nvme0n1p1" );
    QCOMPARE( entry.value( "start" ).toInteger(), 2048 );
    QCOMPARE( entry.value( "size" ).toInteger(), 2048 );
    QCOMPARE( entry.value( "type" ).toString(), guid );
    QVERIFY( !partitions.last().toObject().contains( "type" ) );
}

void
PartedBackendTests::parseMsdos()
{
    MachineTable table;
    QString reason;
    QVERIFY2( parseMachineOutput( dosHeader
                                      + "1:2048s:4095s:2048s:ntfs::boot;\n"
                                        "2:8192s:65535s:57344s:::lba;\n"
                                        "5:10240s:32767s:22528s:ext4::;\n",
                                  table,
                                  &reason ),
              qPrintable( reason ) );
    QCOMPARE( table.labelType, "msdos" );
    QCOMPARE( table.partitions.size(), 3 );
    QCOMPARE( table.partitions[ 1 ].number, 2 );
    QVERIFY( table.partitions[ 1 ].fsType.isEmpty() );
    QCOMPARE( table.partitions[ 1 ].flags, QStringList { "lba" } );
    QCOMPARE( table.partitions[ 2 ].number, 5 );

    QJsonObject json;
    QVERIFY( toSfdiskStyleTableJson( table, json, &reason, { { "/dev/sdb2", "f" }, { "/dev/sdb5", "83" } } ) );
    QCOMPARE( json.value( "label" ).toString(), "dos" );
    const auto entry = json.value( "partitions" ).toArray().last().toObject();
    QCOMPARE( entry.value( "node" ).toString(), "/dev/sdb5" );
    QCOMPARE( entry.value( "start" ).toInteger(), 10240 );
    QCOMPARE( entry.value( "size" ).toInteger(), 22528 );
    QCOMPARE( entry.value( "type" ).toString(), "83" );
}

void
PartedBackendTests::parseEmpty()
{
    MachineTable table;
    QVERIFY( parseMachineOutput( "Warning: test diagnostic\n" + gptHeader, table ) );
    QVERIFY( table.partitions.isEmpty() );
    QJsonObject json;
    QVERIFY( toSfdiskStyleTableJson( table, json ) );
    QVERIFY( json.value( "partitions" ).isArray() );
    QVERIFY( json.value( "partitions" ).toArray().isEmpty() );
}

void
PartedBackendTests::rejectMalformed_data()
{
    QTest::addColumn< QByteArray >( "output" );
    QTest::newRow( "empty" ) << QByteArray();
    QTest::newRow( "missing disk" ) << QByteArray( "BYT;\n" );
    QTest::newRow( "wrong units" ) << QByteArray( "BYT;\n/dev/sda:1024B:scsi:512:512:gpt::;\n" );
    QTest::newRow( "missing fields" ) << gptHeader + "1:2048s:4095s:2048s;\n";
    QTest::newRow( "missing terminator" ) << gptHeader + "1:2048s:4095s:2048s:::";
    QTest::newRow( "inconsistent range" ) << gptHeader + "1:2048s:4095s:2049s:::;\n";
    QTest::newRow( "outside disk" ) << gptHeader + "1:131072s:131072s:1s:::;\n";
    QTest::newRow( "duplicate number" ) << gptHeader + "1:2048s:4095s:2048s:::;\n1:4096s:8191s:4096s:::;\n";
}

void
PartedBackendTests::rejectMalformed()
{
    QFETCH( QByteArray, output );
    MachineTable table;
    QString reason;
    QVERIFY( !parseMachineOutput( output, table, &reason ) );
    QVERIFY( !reason.isEmpty() );
    QVERIFY( table.deviceNode.isEmpty() );
}

void
PartedBackendTests::fsHints()
{
    QCOMPARE( partedFsHint( FileSystem::Ext2 ), "ext2" );
    QCOMPARE( partedFsHint( FileSystem::Ext3 ), "ext3" );
    QCOMPARE( partedFsHint( FileSystem::Ext4 ), "ext4" );
    QCOMPARE( partedFsHint( FileSystem::Fat32 ), "fat32" );
    QCOMPARE( partedFsHint( FileSystem::Fat16 ), "fat16" );
    QCOMPARE( partedFsHint( FileSystem::Ntfs ), "ntfs" );
    QCOMPARE( partedFsHint( FileSystem::Xfs ), "xfs" );
    QCOMPARE( partedFsHint( FileSystem::Btrfs ), "btrfs" );
    QCOMPARE( partedFsHint( FileSystem::LinuxSwap ), "linux-swap" );
    for ( const auto type : { FileSystem::Luks,
                              FileSystem::Luks2,
                              FileSystem::Lvm2_PV,
                              FileSystem::LinuxRaidMember,
                              FileSystem::Zfs,
                              FileSystem::Unformatted,
                              FileSystem::Extended,
                              FileSystem::Unknown } )
    {
        QVERIFY( partedFsHint( type ).isEmpty() );
    }
}

void
PartedBackendTests::flags()
{
    using Flag = PartitionTable::Flag;
    QStringList unsupported;
    QCOMPARE( mapFlagsToParted(
                  PartitionTable::gpt, Flag::Boot | Flag::BiosGrub | Flag::LegacyBoot | Flag::MsftData, &unsupported ),
              ( QStringList { "esp", "bios_grub", "legacy_boot", "msftdata" } ) );
    QVERIFY( unsupported.isEmpty() );
    QCOMPARE( mapFlagsToParted( PartitionTable::msdos, Flag::Boot | Flag::Lba | Flag::Raid | Flag::Lvm, &unsupported ),
              ( QStringList { "boot", "raid", "lvm", "lba" } ) );
    QVERIFY( unsupported.isEmpty() );
    QVERIFY( mapFlagsToParted( PartitionTable::msdos, Flag::BiosGrub | Flag::MsftReserved | Flag::Swap, &unsupported )
                 .isEmpty() );
    QCOMPARE( unsupported, ( QStringList { "swap", "msftres", "bios_grub" } ) );
    QVERIFY( mapFlagsToParted( PartitionTable::gpt, Flag::Lba | Flag::Root, &unsupported ).isEmpty() );
    QCOMPARE( unsupported, ( QStringList { "root", "lba" } ) );
}

void
PartedBackendTests::devicePaths_data()
{
    QTest::addColumn< QString >( "disk" );
    QTest::addColumn< QString >( "path" );
    QTest::newRow( "sd" ) << QString( "/dev/sdb" ) << QString( "/dev/sdb3" );
    QTest::newRow( "nvme" ) << QString( "/dev/nvme0n1" ) << QString( "/dev/nvme0n1p3" );
    QTest::newRow( "mmc" ) << QString( "/dev/mmcblk0" ) << QString( "/dev/mmcblk0p3" );
    QTest::newRow( "loop" ) << QString( "/dev/loop0" ) << QString( "/dev/loop0p3" );
    QTest::newRow( "md" ) << QString( "/dev/md127" ) << QString( "/dev/md127p3" );
}

void
PartedBackendTests::devicePaths()
{
    QFETCH( QString, disk );
    QFETCH( QString, path );
    QCOMPARE( partitionDevicePath( disk, 3 ), path );
}

void
PartedBackendTests::rejectMissingWriteTargets()
{
    DiskDevice device( "test disk", "/dev/calamares-test-unused", 512, 8192 );
    Partition partition( nullptr,
                         device,
                         PartitionRole( PartitionRole::Primary ),
                         new FS::ext4( 2048, 4095, -1, {} ),
                         2048,
                         4095,
                         "/dev/calamares-test-unused1" );

    using Flag = PartitionTable::Flag;
    const auto tableResult = createPartitionTable( nullptr, PartitionTable::msdos );
    QVERIFY( !tableResult.succeeded() );
    QCOMPARE( tableResult.details(), "The target device is missing." );

    const QString missingTarget = QStringLiteral( "The target device or partition is missing." );
    QCOMPARE( createPartition( nullptr, &partition ).details(), missingTarget );
    QCOMPARE( createPartition( &device, nullptr ).details(), missingTarget );
    QCOMPARE( setPartitionFlags( nullptr, &partition, Flag::Boot ).details(), missingTarget );
    QCOMPARE( setPartitionFlags( &device, nullptr, Flag::Boot ).details(), missingTarget );
    QCOMPARE( deletePartition( nullptr, &partition ).details(), missingTarget );
    QCOMPARE( deletePartition( &device, nullptr ).details(), missingTarget );
}

void
PartedBackendTests::resizeRejected()
{
    QCOMPARE( PartitionTool::currentToolName(), "sfdisk" );
    Calamares::JobQueue queue;
    queue.globalStorage()->insert( "partitionTool", QStringLiteral( "PARTED" ) );
    QCOMPARE( PartitionTool::currentToolName(), "parted" );
    queue.globalStorage()->insert( "partitionTool", QStringLiteral( "parted" ) );

    DiskDevice device( "test disk", "/dev/calamares-test-unused", 512, 8192 );
    Partition partition( nullptr,
                         device,
                         PartitionRole( PartitionRole::Primary ),
                         new FS::ext4( 2048, 4095, -1, {} ),
                         2048,
                         4095,
                         "/dev/calamares-test-unused1" );
    partition.setPartitionPath( "/dev/calamares-test-unused7" );
    QCOMPARE( partition.number(), 7 );
    ResizePartitionJob job( &device, &partition, 2048, 6143 );
    // Simulate a previewed range. The error path must leave it untouched.
    partition.setLastSector( 6143 );
    const auto result = job.exec();
    QVERIFY( !result.succeeded() );
    QVERIFY( result.message().contains( "parted" ) );
    QVERIFY( result.message().contains( "resizing existing partitions" ) );
    QVERIFY( result.message().contains( "sfdisk" ) );
    QCOMPARE( partition.lastSector(), 6143 );
}

QTEST_GUILESS_MAIN( PartedBackendTests )
#include "PartedBackendTests.moc"
