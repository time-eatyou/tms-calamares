/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "core/PartitionTablePolicy.h"

#include <QtTest/QtTest>

#include <limits>

class PartitionTablePolicyTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void legacySmallDiskUsesMbr();
    void legacyDiskJustBelowTwoTiBUsesMbr();
    void legacyTwoTiBDiskUsesGptAndBiosBoot();
    void uefiUsesGptAndEsp();
    void fourKnAtTwoTiBUsesGpt();
    void explicitMbrIsRejectedWhenPolicyRequiresGpt();
    void invalidGeometryIsRejected();
    void unknownFirmwareIsRejected();
    void overflowingGeometryIsRejected();
};

void
PartitionTablePolicyTests::legacySmallDiskUsesMbr()
{
    constexpr qint64 sectors = 1000000;
    constexpr qint64 sectorSize = 512;
    const auto result = PartitionTablePolicy::decide( sectors * sectorSize,
                                                      sectors,
                                                      sectorSize,
                                                      PartitionTablePolicy::FirmwareMode::Bios );

    QVERIFY( result.valid );
    QCOMPARE( result.tableType, PartitionTable::msdos );
    QVERIFY( !result.needsBiosBoot );
    QVERIFY( !result.needsEfiSystemPartition );
}

void
PartitionTablePolicyTests::legacyTwoTiBDiskUsesGptAndBiosBoot()
{
    constexpr qint64 sectorSize = 512;
    constexpr qint64 capacity = 2LL * 1024LL * 1024LL * 1024LL * 1024LL;
    const qint64 sectors = capacity / sectorSize;
    const auto result = PartitionTablePolicy::decide( capacity,
                                                      sectors,
                                                      sectorSize,
                                                      PartitionTablePolicy::FirmwareMode::Bios );

    QVERIFY( result.valid );
    QCOMPARE( result.tableType, PartitionTable::gpt );
    QVERIFY( result.needsBiosBoot );
    QVERIFY( !result.needsEfiSystemPartition );
}

void
PartitionTablePolicyTests::legacyDiskJustBelowTwoTiBUsesMbr()
{
    constexpr qint64 sectorSize = 512;
    constexpr qint64 threshold = 2LL * 1024LL * 1024LL * 1024LL * 1024LL;
    const qint64 capacity = threshold - sectorSize;
    const auto result = PartitionTablePolicy::decide( capacity,
                                                      capacity / sectorSize,
                                                      sectorSize,
                                                      PartitionTablePolicy::FirmwareMode::Bios );

    QVERIFY( result.valid );
    QCOMPARE( result.tableType, PartitionTable::msdos );
}

void
PartitionTablePolicyTests::uefiUsesGptAndEsp()
{
    constexpr qint64 sectorSize = 4096;
    constexpr qint64 sectors = 1000000;
    const auto result = PartitionTablePolicy::decide( sectors * sectorSize,
                                                      sectors,
                                                      sectorSize,
                                                      PartitionTablePolicy::FirmwareMode::Uefi );

    QVERIFY( result.valid );
    QCOMPARE( result.tableType, PartitionTable::gpt );
    QVERIFY( !result.needsBiosBoot );
    QVERIFY( result.needsEfiSystemPartition );
}

void
PartitionTablePolicyTests::fourKnAtTwoTiBUsesGpt()
{
    constexpr qint64 sectorSize = 4096;
    constexpr qint64 capacity = 2LL * 1024LL * 1024LL * 1024LL * 1024LL;
    const auto result = PartitionTablePolicy::decide( capacity,
                                                      capacity / sectorSize,
                                                      sectorSize,
                                                      PartitionTablePolicy::FirmwareMode::Bios );

    QVERIFY( result.valid );
    QCOMPARE( result.tableType, PartitionTable::gpt );
    QVERIFY( result.needsBiosBoot );
}

void
PartitionTablePolicyTests::explicitMbrIsRejectedWhenPolicyRequiresGpt()
{
    constexpr qint64 sectorSize = 512;
    constexpr qint64 capacity = 3LL * 1024LL * 1024LL * 1024LL * 1024LL;
    const auto result = PartitionTablePolicy::decide( capacity,
                                                      capacity / sectorSize,
                                                      sectorSize,
                                                      PartitionTablePolicy::FirmwareMode::Bios,
                                                      PartitionTable::msdos );

    QVERIFY( !result.valid );
    QVERIFY( !result.error.isEmpty() );
}

void
PartitionTablePolicyTests::invalidGeometryIsRejected()
{
    const auto result = PartitionTablePolicy::decide( 1024, 3, 512, PartitionTablePolicy::FirmwareMode::Bios );

    QVERIFY( !result.valid );
    QVERIFY( result.error.contains( QStringLiteral( "does not match" ) ) );
}

void
PartitionTablePolicyTests::unknownFirmwareIsRejected()
{
    const auto result = PartitionTablePolicy::decide( 1024 * 1024,
                                                      2048,
                                                      512,
                                                      PartitionTablePolicy::FirmwareMode::Unknown );

    QVERIFY( !result.valid );
    QVERIFY( result.error.contains( QStringLiteral( "unknown" ) ) );
}

void
PartitionTablePolicyTests::overflowingGeometryIsRejected()
{
    const auto result = PartitionTablePolicy::decide( std::numeric_limits< qint64 >::max(),
                                                      std::numeric_limits< qint64 >::max(),
                                                      2,
                                                      PartitionTablePolicy::FirmwareMode::Bios );

    QVERIFY( !result.valid );
    QVERIFY( result.error.contains( QStringLiteral( "overflows" ) ) );
}

QTEST_GUILESS_MAIN( PartitionTablePolicyTests )

#include "PartitionTablePolicyTests.moc"
