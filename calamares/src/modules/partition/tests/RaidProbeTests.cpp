/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "core/RaidProbe.h"

#include <QtTest/QtTest>

class RaidProbeTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void parsesActiveArray();
    void detectsChangingOrDegradedArray();
    void mergesMdadmMetadataAndNormalizesPath();
    void recognizesExplicitInactiveAssemblyCandidate();
    void parsesReadOnlyAndMultilineMetadata();
    void rejectsUnknownAssemblyCount();
    void ignoresDeviceCountAsMember();
    void rejectsMetadataConflict();
    void rejectsUnsupportedAssemblyLevel();
    void doesNotTreatMdstatPreambleAsArray();
    void recognizesSingleDiskImsmRelease();
    void rejectsUnsafeImsmReleaseLayouts();
};

void
RaidProbeTests::parsesActiveArray()
{
    const QString mdstat = QStringLiteral(
        "Personalities : [raid1]\n"
        "md0 : active raid1 sdb1[1] sda1[0]\n"
        "      1048576 blocks super 1.2 [2/2] [UU]\n"
        "unused devices: <none>\n" );

    const auto arrays = PartitionRaid::parseMdstat( mdstat );

    QCOMPARE( arrays.size(), 1 );
    const auto& array = arrays.constFirst();
    QCOMPARE( array.devicePath, QStringLiteral( "/dev/md0" ) );
    QCOMPARE( array.level, QStringLiteral( "raid1" ) );
    QCOMPARE( array.state, PartitionRaid::ArrayState::Active );
    QCOMPARE( array.activeDevices, 2 );
    QCOMPARE( array.expectedDevices, 2 );
    const QStringList expectedMembers { QStringLiteral( "/dev/sdb1" ), QStringLiteral( "/dev/sda1" ) };
    QCOMPARE( array.members, expectedMembers );
    QVERIFY( array.supportedNativeRaid1 );
}

void
RaidProbeTests::detectsChangingOrDegradedArray()
{
    const QString mdstat = QStringLiteral(
        "md1 : active raid1 sda2[0] sdb2[1]\n"
        "      1048576 blocks super 1.2 [2/1] [U_]\n"
        "      [>....................]  recovery = 0.1%%\n" );

    const QString metadata = QStringLiteral( "ARRAY /dev/md1 metadata=1.2 UUID=degraded level=raid1\n" );
    const auto arrays = PartitionRaid::mergeSnapshots( PartitionRaid::parseMdstat( mdstat ),
                                                       PartitionRaid::parseMdadmScan( metadata ) );

    QCOMPARE( arrays.size(), 1 );
    const auto& array = arrays.constFirst();
    QCOMPARE( array.state, PartitionRaid::ArrayState::Recovery );
    QCOMPARE( array.activeDevices, 1 );
    QCOMPARE( array.expectedDevices, 2 );
    QVERIFY( !array.supportedNativeRaid1 );
    QVERIFY( array.supportReason.contains( QStringLiteral( "changing state" ) ) );
}

void
RaidProbeTests::mergesMdadmMetadataAndNormalizesPath()
{
    const QString mdstat = QStringLiteral(
        "md0 : active raid1 sdb1[1] sda1[0]\n"
        "      1048576 blocks [2/2] [UU]\n" );
    const QString metadata = QStringLiteral(
        "ARRAY /dev/md/0 metadata=1.2 UUID=aaaa-bbbb name=host:0 level=raid1 num-devices=2 devices=/dev/sda1,/dev/sdb1\n" );

    const auto arrays = PartitionRaid::mergeSnapshots( PartitionRaid::parseMdstat( mdstat ),
                                                       PartitionRaid::parseMdadmScan( metadata ) );

    QCOMPARE( arrays.size(), 1 );
    const auto& array = arrays.constFirst();
    QCOMPARE( array.devicePath, QStringLiteral( "/dev/md0" ) );
    QCOMPARE( array.uuid, QStringLiteral( "aaaa-bbbb" ) );
    QCOMPARE( array.metadata, QStringLiteral( "1.2" ) );
    QCOMPARE( array.name, QStringLiteral( "host:0" ) );
    QVERIFY( array.members.contains( QStringLiteral( "/dev/sda1" ) ) );
    QVERIFY( array.members.contains( QStringLiteral( "/dev/sdb1" ) ) );
    QVERIFY( array.supportedNativeRaid1 );
    QVERIFY( !PartitionRaid::toVariantList( arrays ).isEmpty() );
}

void
RaidProbeTests::recognizesExplicitInactiveAssemblyCandidate()
{
    const auto arrays = PartitionRaid::parseMdadmScan(
        QStringLiteral( "ARRAY /dev/md/1 metadata=1.2 UUID=cccc level=raid1 num-devices=2 devices=/dev/sdc1,/dev/sdd1\n" ) );

    QCOMPARE( arrays.size(), 1 );
    QVERIFY( arrays.constFirst().readOnlyAssemblyCandidate );
    QVERIFY( arrays.constFirst().assemblyReason.contains( QStringLiteral( "explicit" ) ) );
}

void
RaidProbeTests::ignoresDeviceCountAsMember()
{
    const auto arrays = PartitionRaid::parseMdadmScan(
        QStringLiteral( "ARRAY /dev/md/3 metadata=1.2 UUID=dddd level=raid1 num-devices=2 devices=2,/dev/sde1,/dev/sdf1\n" ) );

    QCOMPARE( arrays.size(), 1 );
    const auto& array = arrays.constFirst();
    const QStringList expectedMembers { QStringLiteral( "/dev/sde1" ), QStringLiteral( "/dev/sdf1" ) };
    QCOMPARE( array.members, expectedMembers );
    QVERIFY( array.readOnlyAssemblyCandidate );
}

void
RaidProbeTests::rejectsMetadataConflict()
{
    const auto status = PartitionRaid::parseMdstat(
        QStringLiteral( "md2 : active raid1 sde1[0] sdf1[1]\n      1048576 blocks super 1.2 [2/2] [UU]\n" ) );
    const auto metadata = PartitionRaid::parseMdadmScan(
        QStringLiteral( "ARRAY /dev/md2 metadata=1.2 UUID=conflict level=raid5 devices=/dev/sde1,/dev/sdf1\n" ) );
    const auto arrays = PartitionRaid::mergeSnapshots( status, metadata );

    QCOMPARE( arrays.size(), 1 );
    QVERIFY( arrays.constFirst().identityConflict );
    QVERIFY( !arrays.constFirst().supportedNativeRaid1 );
    QVERIFY( !arrays.constFirst().readOnlyAssemblyCandidate );
}

void
RaidProbeTests::rejectsUnsupportedAssemblyLevel()
{
    const auto arrays = PartitionRaid::parseMdadmScan(
        QStringLiteral( "ARRAY /dev/md/4 metadata=1.2 UUID=eeee level=raid5 devices=/dev/sdg1,/dev/sdh1\n" ) );

    QCOMPARE( arrays.size(), 1 );
    QVERIFY( !arrays.constFirst().readOnlyAssemblyCandidate );
    QVERIFY( arrays.constFirst().assemblyReason.contains( QStringLiteral( "only RAID1" ) ) );
}

void
RaidProbeTests::doesNotTreatMdstatPreambleAsArray()
{
    const auto arrays = PartitionRaid::parseMdstat( QStringLiteral( "Personalities : [raid1]\nunused devices: <none>\n" ) );

    QVERIFY( arrays.isEmpty() );
}

void RaidProbeTests::parsesReadOnlyAndMultilineMetadata()
{
    const auto status = PartitionRaid::parseMdstat( QStringLiteral(
        "md0 : active (read-only) raid1 sda2[0] sdb2[1]\n  4096 blocks super 1.2 [2/2] [UU]\n" ) );
    const auto metadata = PartitionRaid::parseMdadmScan( QStringLiteral(
        "ARRAY /dev/md0 level=raid1 num-devices=2 metadata=1.2 UUID=1234\n"
        "    devices=/dev/sda2,/dev/sdb2\n" ) );
    const auto merged = PartitionRaid::mergeSnapshots( status, metadata );
    QCOMPARE( merged.size(), 1 );
    QCOMPARE( merged.first().members.size(), 2 );
    QVERIFY( merged.first().supportedNativeRaid1 );
    QVERIFY( !merged.first().readOnlyAssemblyCandidate );
}
void RaidProbeTests::rejectsUnknownAssemblyCount()
{
    const auto arrays = PartitionRaid::parseMdadmScan( QStringLiteral(
        "ARRAY /dev/md0 level=raid1 metadata=1.2 UUID=1234 devices=/dev/sda2,/dev/sdb2\n" ) );
    QVERIFY( !arrays.first().readOnlyAssemblyCandidate );
}

void RaidProbeTests::recognizesSingleDiskImsmRelease()
{
    const QString mdstat = QStringLiteral(
        "md126 : active raid1 sdb[0]\n"
        "      976759808 blocks super external:/md127/0 [2/1] [_U]\n"
        "md127 : inactive sdb[0](S)\n"
        "      2776 blocks super external:imsm\n" );
    const auto snapshot = PartitionRaid::toVariantList( PartitionRaid::parseMdstat( mdstat ) );
    QString reason;
    const QVariantMap plan = PartitionRaid::singleDiskImsmReleasePlan( snapshot, QStringLiteral( "/dev/sdb" ), &reason );

    QVERIFY2( !plan.isEmpty(), qPrintable( reason ) );
    QVERIFY( plan.value( QStringLiteral( "imsmSingleDiskRelease" ) ).toBool() );
    QCOMPARE( plan.value( QStringLiteral( "releaseNode" ) ).toString(), QStringLiteral( "/dev/md126" ) );
    QCOMPARE( plan.value( QStringLiteral( "stopNodes" ) ).toStringList(),
              QStringList( { QStringLiteral( "/dev/md126" ), QStringLiteral( "/dev/md127" ) } ) );
}

void RaidProbeTests::rejectsUnsafeImsmReleaseLayouts()
{
    const QString complete = QStringLiteral(
        "md126 : active raid1 sdb[0] sdc[1]\n"
        "      976759808 blocks super external:/md127/0 [2/2] [UU]\n"
        "md127 : inactive sdb[0](S) sdc[1](S)\n"
        "      2776 blocks super external:imsm\n" );
    QString reason;
    QVERIFY( PartitionRaid::singleDiskImsmReleasePlan(
                 PartitionRaid::toVariantList( PartitionRaid::parseMdstat( complete ) ),
                 QStringLiteral( "/dev/sdb" ),
                 &reason )
                 .isEmpty() );
    QVERIFY( !reason.isEmpty() );

    const QString unrelated = QStringLiteral(
        "md126 : active raid1 sdb[0]\n"
        "      976759808 blocks super external:/md125/0 [2/1] [_U]\n"
        "md127 : inactive sdb[0](S)\n"
        "      2776 blocks super external:imsm\n" );
    QVERIFY( PartitionRaid::singleDiskImsmReleasePlan(
                 PartitionRaid::toVariantList( PartitionRaid::parseMdstat( unrelated ) ),
                 QStringLiteral( "/dev/sdb" ),
                 &reason )
                 .isEmpty() );
}

QTEST_GUILESS_MAIN( RaidProbeTests )

#include "RaidProbeTests.moc"
