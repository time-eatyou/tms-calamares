/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-FileCopyrightText: 2014 Aurélien Gâteau <agateau@kde.org>
 *   SPDX-FileCopyrightText: 2014-2015 Teo Mrnjavac <teo@kde.org>
 *   SPDX-FileCopyrightText: 2017-2019 Adriaan de Groot <groot@kde.org>
 *   SPDX-FileCopyrightText: 2018 Caio Carvalho <caiojcarvalho@gmail.com>
 *   SPDX-FileCopyrightText: 2019 Collabora Ltd <arnaud.ferraris@collabora.com>
 *   SPDX-License-Identifier: GPL-3.0-or-later
 *
 *   Calamares is Free Software: see the License-Identifier above.
 *
 */

#include "core/PartitionCoreModule.h"

#include "core/BootLoaderModel.h"
#include "core/ColorUtils.h"
#include "core/DeviceList.h"
#include "core/DeviceModel.h"
#include "core/KPMHelpers.h"
#include "core/PartUtils.h"
#include "core/PartitionInfo.h"
#include "core/PartitionModel.h"
#include "core/PartitionTablePolicy.h"
#include "core/RaidProbe.h"
#include "core/StorageExecutionGuard.h"
#include "core/DeviceIdentity.h"
#include <QJsonArray>
#include "jobs/AutoMountManagementJob.h"
#include "jobs/ChangeFilesystemLabelJob.h"
#include "jobs/ClearMountsJob.h"
#include "jobs/ClearTempMountsJob.h"
#include "jobs/CreatePartitionJob.h"
#include "jobs/CreatePartitionTableJob.h"
#include "jobs/CreateVolumeGroupJob.h"
#include "jobs/DeactivateVolumeGroupJob.h"
#include "jobs/DeletePartitionJob.h"
#include "jobs/FillGlobalStorageJob.h"
#include "jobs/FormatPartitionJob.h"
#include "jobs/RemoveVolumeGroupJob.h"
#include "jobs/ResizePartitionJob.h"
#include "jobs/ResizeVolumeGroupJob.h"
#include "jobs/SetPartitionFlagsJob.h"

#ifdef DEBUG_PARTITION_BAIL_OUT
#include "JobExample.h"
#endif
#include "GlobalStorage.h"
#include "JobQueue.h"
#include "partition/PartitionIterator.h"
#include "partition/PartitionQuery.h"
#include "partition/Sync.h"
#include "utils/Logger.h"
#include "utils/System.h"
#include "utils/Traits.h"
#include "utils/Units.h"
#include "utils/Variant.h"

// KPMcore
#include <kpmcore/backend/corebackend.h>
#include <kpmcore/backend/corebackendmanager.h>
#include <kpmcore/core/device.h>
#include <kpmcore/core/lvmdevice.h>
#include <kpmcore/core/partition.h>
#include <kpmcore/core/softwareraid.h>
#include <kpmcore/core/volumemanagerdevice.h>
#include <kpmcore/fs/filesystemfactory.h>
#include <kpmcore/fs/luks.h>
#include <kpmcore/fs/lvm2_pv.h>

// Qt
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QThread>
#include <QVariantMap>
#include <QStandardItemModel>
#include <QtConcurrent/QtConcurrent>

using Calamares::Partition::isPartitionFreeSpace;
using Calamares::Partition::isPartitionNew;
using Calamares::Partition::PartitionIterator;

static QString
unescapeProcPath( QString path )
{
    return path.replace( QStringLiteral( "\\040" ), QStringLiteral( " " ) )
        .replace( QStringLiteral( "\\011" ), QStringLiteral( "\t" ) )
        .replace( QStringLiteral( "\\134" ), QStringLiteral( "\\" ) );
}

static bool
raidMemberIsActive( const QString& path )
{
    QFile mounts( QStringLiteral( "/proc/self/mounts" ) );
    if ( mounts.open( QIODevice::ReadOnly | QIODevice::Text ) )
    {
        while ( !mounts.atEnd() )
        {
            const QStringList fields = QString::fromLocal8Bit( mounts.readLine() ).simplified().split( ' ' );
            if ( !fields.isEmpty() && unescapeProcPath( fields.first() ) == path )
            {
                return true;
            }
        }
    }

    QFile swaps( QStringLiteral( "/proc/swaps" ) );
    if ( swaps.open( QIODevice::ReadOnly | QIODevice::Text ) )
    {
        (void)swaps.readLine();
        while ( !swaps.atEnd() )
        {
            const QStringList fields = QString::fromLocal8Bit( swaps.readLine() ).simplified().split( ' ' );
            if ( !fields.isEmpty() && fields.first() == path )
            {
                return true;
            }
        }
    }
    return false;
}

static QStringList
raidMemberHolders( const QString& path )
{
    const QString name = QFileInfo( path ).fileName();
    const QDir holders( QStringLiteral( "/sys/class/block/%1/holders" ).arg( name ) );
    return holders.exists() ? holders.entryList( QDir::Dirs | QDir::NoDotAndDotDot ) : QStringList();
}

static QVariantMap
raidAssemblyRecord( const PartitionRaid::ArrayInfo& array, const QString& reason )
{
    QVariantMap record;
    record.insert( QStringLiteral( "devicePath" ), array.devicePath );
    record.insert( QStringLiteral( "uuid" ), array.uuid );
    record.insert( QStringLiteral( "level" ), array.level );
    record.insert( QStringLiteral( "metadata" ), array.metadata );
    record.insert( QStringLiteral( "members" ), array.members );
    record.insert( QStringLiteral( "reason" ), reason );
    return record;
}

// Keep ownership independently of global storage, including across rescans.
static QVariantMap installerAssembledArrays;
static QMutex installerAssembledArraysMutex;

static void
releaseInstallerReadOnlyArrays()
{
    if ( auto* queue = Calamares::JobQueue::instance(); queue && queue->isRunning() )
    {
        return;
    }
    QMutexLocker locker( &installerAssembledArraysMutex );
    for ( auto it = installerAssembledArrays.begin(); it != installerAssembledArrays.end(); )
    {
        const QString node = it.key();
        const QString name = QFileInfo( node ).canonicalFilePath().section( '/', -1 );
        QFile uuid( QStringLiteral( "/sys/class/block/%1/md/uuid" ).arg( name ) );
        QFile state( QStringLiteral( "/sys/class/block/%1/md/array_state" ).arg( name ) );
        QString reason;
        // Never stop an array promoted for installation, or a replacement at the same path.
        if ( name.isEmpty() || !uuid.open( QIODevice::ReadOnly )
             || QString::fromUtf8( uuid.readAll() ).trimmed() != it.value().toMap().value( "sysUuid" ).toString()
             || !state.open( QIODevice::ReadOnly )
             || QString::fromUtf8( state.readAll() ).trimmed() != QStringLiteral( "readonly" )
             || !PartitionStorage::verifyUnused( { node }, &reason ) )
        {
            cDebug() << "Retaining installer-assembled RAID array" << node << reason;
            ++it;
            continue;
        }
        const auto result = Calamares::System::runCommand( { "mdadm", "--stop", node }, std::chrono::seconds( 10 ) );
        if ( result.getExitCode() == 0 )
        {
            it = installerAssembledArrays.erase( it );
        }
        else
        {
            cWarning() << "Could not release installer-assembled RAID array" << node << result.getOutput();
            ++it;
        }
    }
}

static QVariantList
assembleReadOnlyRaidCandidates( const QList< PartitionRaid::ArrayInfo >& arrays )
{
    QVariantList assembled;
    QVariantList failures;
    for ( const auto& array : arrays )
    {
        QString reason;
        if ( !PartitionRaid::isReadOnlyAssemblyCandidate( array, &reason ) )
        {
            cDebug() << "Skipping software RAID assembly candidate" << array.devicePath << ":" << reason;
            continue;
        }

        QStringList busy;
        for ( const QString& member : array.members )
        {
            if ( raidMemberIsActive( member ) )
            {
                busy.append( QStringLiteral( "%1 is mounted or used as swap" ).arg( member ) );
            }
            const QStringList holders = raidMemberHolders( member );
            if ( !holders.isEmpty() )
            {
                busy.append( QStringLiteral( "%1 has holders: %2" ).arg( member, holders.join( ", " ) ) );
            }
        }
        if ( !busy.isEmpty() )
        {
            failures.append( raidAssemblyRecord( array, busy.join( "; " ) ) );
            cWarning() << "Skipping software RAID assembly because members are in use:" << busy;
            continue;
        }

        QStringList command { "mdadm", "--assemble", "--readonly", "--uuid", array.uuid,
                              array.devicePath };
        command += array.members;
        cDebug() << "Software RAID controlled read-only assembly command:" << Logger::RedactedCommand( command );
        const auto result = Calamares::System::runCommand( command, std::chrono::seconds( 30 ) );
        cDebug() << "Software RAID controlled read-only assembly result: exit" << result.getExitCode() << "output:\n"
                 << Logger::NoQuote << result.getOutput();
        if ( result.getExitCode() == 0 )
        {
            auto record = raidAssemblyRecord( array, QStringLiteral( "assembled read-only by installer" ) );
            const QString name = QFileInfo( array.devicePath ).canonicalFilePath().section( '/', -1 );
            QFile uuid( QStringLiteral( "/sys/class/block/%1/md/uuid" ).arg( name ) );
            if ( !name.isEmpty() && uuid.open( QIODevice::ReadOnly ) )
            {
                const QString sysUuid = QString::fromUtf8( uuid.readAll() ).trimmed();
                if ( !sysUuid.isEmpty() )
                {
                    record.insert( "sysUuid", sysUuid );
                    QMutexLocker locker( &installerAssembledArraysMutex );
                    installerAssembledArrays.insert( array.devicePath, record );
                }
            }
            assembled.append( record );
        }
        else
        {
            failures.append( raidAssemblyRecord( array,
                                                 QStringLiteral( "mdadm assembly failed with exit %1: %2" )
                                                     .arg( result.getExitCode() )
                                                     .arg( result.getOutput() ) ) );
        }
    }

    if ( !assembled.isEmpty() )
    {
        Calamares::Partition::sync();
    }
    if ( auto* queue = Calamares::JobQueue::instance(); queue && queue->globalStorage() )
    {
        QMutexLocker locker( &installerAssembledArraysMutex );
        queue->globalStorage()->insert( "storageRaidAssembled", installerAssembledArrays.values() );
        queue->globalStorage()->insert( "storageRaidAssemblyFailures", failures );
    }
    return assembled;
}

static void
recordSoftwareRaidProbe()
{
    const auto mdstat = Calamares::System::runCommand( { "cat", "/proc/mdstat" }, std::chrono::seconds( 5 ) );
    cDebug() << "Software RAID read-only probe: /proc/mdstat exit" << mdstat.getExitCode() << "output:\n"
             << Logger::NoQuote << mdstat.getOutput();

    const auto metadata = Calamares::System::runCommand(
        { "mdadm", "--examine", "--verbose", "--scan", "--config=partitions" }, std::chrono::seconds( 30 ) );
    cDebug() << "Software RAID read-only probe: mdadm --examine --verbose --scan --config=partitions exit"
             << metadata.getExitCode()
             << "output:\n" << Logger::NoQuote << metadata.getOutput();
    if ( auto* queue = Calamares::JobQueue::instance(); queue && queue->globalStorage() )
    {
        auto* gs = queue->globalStorage();
        gs->insert( "storageRaidMetadata", metadata.getOutput() );
        gs->insert( "storageRaidStatus", mdstat.getOutput() );

        auto status = PartitionRaid::parseMdstat( mdstat.getOutput() );
        auto metadataSnapshot = PartitionRaid::parseMdadmScan( metadata.getOutput() );
        auto snapshot = PartitionRaid::mergeSnapshots( status, metadataSnapshot );
        assembleReadOnlyRaidCandidates( snapshot );

        if ( !queue->globalStorage()->value( "storageRaidAssembled" ).toList().isEmpty() )
        {
            const auto refreshedStatus
                = Calamares::System::runCommand( { "cat", "/proc/mdstat" }, std::chrono::seconds( 5 ) );
            const auto refreshedMetadata = Calamares::System::runCommand(
                { "mdadm", "--examine", "--verbose", "--scan", "--config=partitions" }, std::chrono::seconds( 30 ) );
            status = PartitionRaid::parseMdstat( refreshedStatus.getOutput() );
            metadataSnapshot = PartitionRaid::parseMdadmScan( refreshedMetadata.getOutput() );
            snapshot = PartitionRaid::mergeSnapshots( status, metadataSnapshot );
        }
        for ( const auto& array : snapshot )
        {
            cDebug() << "Software RAID snapshot:" << array.devicePath << "level" << array.level << "metadata"
                     << array.metadata << "state" << PartitionRaid::stateName( array.state ) << "uuid" << array.uuid
                     << "members" << array.members << "supported native RAID1" << array.supportedNativeRaid1
                     << "reason" << array.supportReason;
        }
        gs->insert( "storageRaidSnapshot", PartitionRaid::toVariantList( snapshot ) );
    }
}

static QVariantList
currentSoftwareRaidSnapshot( QString* error )
{
    const auto mdstat = Calamares::System::runCommand( { "cat", "/proc/mdstat" }, std::chrono::seconds( 5 ) );
    const auto metadata = Calamares::System::runCommand(
        { "mdadm", "--examine", "--verbose", "--scan", "--config=partitions" }, std::chrono::seconds( 30 ) );
    if ( mdstat.getExitCode() != 0 || metadata.getExitCode() != 0 )
    {
        if ( error )
        {
            *error = QStringLiteral( "Could not re-probe the software RAID topology." );
        }
        return {};
    }
    return PartitionRaid::toVariantList( PartitionRaid::mergeSnapshots(
        PartitionRaid::parseMdstat( mdstat.getOutput() ), PartitionRaid::parseMdadmScan( metadata.getOutput() ) ) );
}

PartitionCoreModule::RefreshHelper::RefreshHelper( PartitionCoreModule* module )
    : m_module( module )
{
}

PartitionCoreModule::RefreshHelper::~RefreshHelper()
{
    m_module->refreshAfterModelChange();
}

class OperationHelper
{
public:
    OperationHelper( PartitionModel* model, PartitionCoreModule* core )
        : m_coreHelper( core )
        , m_modelHelper( model )
    {
    }

    OperationHelper( const OperationHelper& ) = delete;
    OperationHelper& operator=( const OperationHelper& ) = delete;

private:
    // Keep these in order: first the model needs to finish,
    // then refresh is called. Remember that destructors are
    // called in *reverse* order of declaration in this class.
    PartitionCoreModule::RefreshHelper m_coreHelper;
    PartitionModel::ResetHelper m_modelHelper;
};


//- DeviceInfo ---------------------------------------------
// Some jobs have an updatePreview some don't
DECLARE_HAS_METHOD( updatePreview )

template < typename Job >
void
updatePreview( Job* job, const std::true_type& )
{
    job->updatePreview();
}

template < typename Job >
void
updatePreview( Job*, const std::false_type& )
{
}

template < typename Job >
void
updatePreview( Job* job )
{
    updatePreview( job, has_updatePreview< Job > {} );
}

/**
 * Owns the Device, PartitionModel and the jobs
 */
struct PartitionCoreModule::DeviceInfo
{
    DeviceInfo( Device* );
    ~DeviceInfo();
    QScopedPointer< Device > device;
    QScopedPointer< PartitionModel > partitionModel;
    const QScopedPointer< Device > immutableDevice;

    // To check if LVM VGs are deactivated
    bool isAvailable;

    void forgetChanges();
    bool isDirty() const;

    const Calamares::JobList& jobs() const { return m_jobs; }

    /** @brief Take the jobs of the given type that apply to @p partition
     *
     * Returns a job pointer to the job that has just been removed.
     */
    template < typename Job >
    Calamares::job_ptr takeJob( Partition* partition )
    {
        for ( auto it = m_jobs.begin(); it != m_jobs.end(); )
        {
            Job* job = qobject_cast< Job* >( it->data() );
            if ( job && job->partition() == partition )
            {
                Calamares::job_ptr p = *it;
                it = m_jobs.erase( it );
                return p;
            }
            else
            {
                ++it;
            }
        }

        return Calamares::job_ptr( nullptr );
    }

    /** @brief Take the jobs of any type that apply to @p partition */
    void takeJobs( Partition* partition )
    {
        for ( auto it = m_jobs.begin(); it != m_jobs.end(); )
        {
            PartitionJob* job = qobject_cast< PartitionJob* >( it->data() );
            if ( job && job->partition() == partition )
            {
                it = m_jobs.erase( it );
            }
            else
            {
                ++it;
            }
        }
    }

    /** @brief Add a job of given type to the job list
     */
    template < typename Job, typename... Args >
    Calamares::Job* makeJob( Args... a )
    {
        auto* job = new Job( device.get(), a... );
        updatePreview( job );
        m_jobs << Calamares::job_ptr( job );
        return job;
    }

private:
    Calamares::JobList m_jobs;
};


PartitionCoreModule::DeviceInfo::DeviceInfo( Device* _device )
    : device( _device )
    , partitionModel( new PartitionModel )
    , immutableDevice( new Device( *_device ) )
    , isAvailable( true )
{
    QString reason;
    if ( !PartitionStorage::rememberDevice( _device, &reason ) )
    {
        cWarning() << "Storage baseline unavailable:" << reason;
    }
}

PartitionCoreModule::DeviceInfo::~DeviceInfo() {}


void
PartitionCoreModule::DeviceInfo::forgetChanges()
{
    m_jobs.clear();
    for ( auto it = PartitionIterator::begin( device.data() ); it != PartitionIterator::end( device.data() ); ++it )
    {
        PartitionInfo::reset( *it );
    }
    partitionModel->revert();
}


bool
PartitionCoreModule::DeviceInfo::isDirty() const
{
    if ( !m_jobs.isEmpty() )
    {
        return true;
    }

    for ( auto it = PartitionIterator::begin( device.data() ); it != PartitionIterator::end( device.data() ); ++it )
    {
        if ( PartitionInfo::isDirty( *it ) )
        {
            return true;
        }
    }

    return false;
}

//- PartitionCoreModule ------------------------------------
PartitionCoreModule::PartitionCoreModule( QObject* parent )
    : QObject( parent )
    , m_deviceModel( new DeviceModel( this ) )
    , m_bootLoaderModel( new BootLoaderModel( this ) )
{
    connect( QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, [this]() {
        QMutexLocker locker( &m_revertMutex );
        releaseInstallerReadOnlyArrays();
    } );
    if ( !m_kpmcore )
    {
        qFatal( "Failed to initialize KPMcore backend" );
    }
}


void
PartitionCoreModule::init( bool enableOsProber )
{
    QMutexLocker locker( &m_revertMutex );
    m_enableOsProber = enableOsProber;
    doInit();
}


void
PartitionCoreModule::doInit()
{
    if ( auto* queue = Calamares::JobQueue::instance(); queue && queue->isRunning() )
    { cWarning() << "Refusing to rescan while storage jobs are running."; return; }
    FileSystemFactory::init();
    recordSoftwareRaidProbe();

    using DeviceList = QList< Device* >;
    DeviceList devices = PartUtils::getDevices( PartUtils::DeviceType::WritableOnly );

    cDebug() << "LIST OF DETECTED DEVICES:";
    cDebug() << Logger::SubEntry << "node\tcapacity\tname\tprettyName";
    for ( auto device : devices )
    {
        if ( device )
        {
            // Gives ownership of the Device* to the DeviceInfo object
            auto deviceInfo = new DeviceInfo( device );
            m_deviceInfos << deviceInfo;
            cDebug() << Logger::SubEntry << device->deviceNode() << device->capacity()
                     << Logger::RedactedName( "DevName", device->name() )
                     << Logger::RedactedName( "DevNamePretty", device->prettyName() );
        }
        else
        {
            cDebug() << Logger::SubEntry << "(skipped null device)";
        }
    }
    cDebug() << Logger::SubEntry << devices.count() << "devices detected.";
    m_deviceModel->init( devices );

    // The following PartUtils::runOsprober call in turn calls PartUtils::canBeResized,
    // which relies on a working DeviceModel.
    if ( m_enableOsProber )
    {
        m_osproberLines = PartUtils::runOsprober( this->deviceModel() );
    }
    else
    {
        cDebug() << "Skipping os-prober because it is disabled in the partition configuration.";
        m_osproberLines.clear();
    }

    // We perform a best effort of filling out filesystem UUIDs in m_osproberLines
    // because we will need them later on in PartitionModel if partition paths
    // change.
    // It is a known fact that /dev/sda1-style device paths aren't persistent
    // across reboots (and this doesn't affect us), but partition numbers can also
    // change at runtime against our will just for shits and giggles.
    // But why would that ever happen? What system could possibly be so poorly
    // designed that it requires a partition path rearrangement at runtime?
    // Logical partitions on an MSDOS disklabel of course.
    // See DeletePartitionJob::updatePreview.
    for ( auto deviceInfo : m_deviceInfos )
    {
        for ( auto it = PartitionIterator::begin( deviceInfo->device.data() );
              it != PartitionIterator::end( deviceInfo->device.data() );
              ++it )
        {
            Partition* partition = *it;
            for ( auto jt = m_osproberLines.begin(); jt != m_osproberLines.end(); ++jt )
            {
                if ( jt->path == partition->partitionPath()
                     && partition->fileSystem().supportGetUUID() != FileSystem::cmdSupportNone
                     && !partition->fileSystem().uuid().isEmpty() )
                {
                    jt->uuid = partition->fileSystem().uuid();
                }
            }
        }
    }

    for ( auto deviceInfo : m_deviceInfos )
    {
        deviceInfo->partitionModel->init( deviceInfo->device.data(), m_osproberLines );
    }

    DeviceList bootLoaderDevices;

    for ( DeviceList::Iterator it = devices.begin(); it != devices.end(); ++it )
    {
        if ( ( *it )->type() != Device::Type::Disk_Device )
        {
            cDebug() << "Ignoring device that is not Disk_Device to bootLoaderDevices list.";
            continue;
        }
        else
        {
            bootLoaderDevices.append( *it );
        }
    }

    m_bootLoaderModel->init( bootLoaderDevices );

    scanForLVMPVs();

    //FIXME: this should be removed in favor of
    //       proper KPM support for EFI
    if ( PartUtils::isEfiSystem() )
    {
        scanForEfiSystemPartitions();
    }
}

PartitionCoreModule::~PartitionCoreModule()
{
    qDeleteAll( m_deviceInfos );
}

DeviceModel*
PartitionCoreModule::deviceModel() const
{
    return m_deviceModel;
}

BootLoaderModel*
PartitionCoreModule::bootLoaderModel() const
{
    return m_bootLoaderModel;
}

PartitionModel*
PartitionCoreModule::partitionModelForDevice( const Device* device ) const
{
    DeviceInfo* info = infoForDevice( device );
    Q_ASSERT( info );
    return info->partitionModel.data();
}


Device*
PartitionCoreModule::immutableDeviceCopy( const Device* device )
{
    Q_ASSERT( device );
    DeviceInfo* info = infoForDevice( device );
    if ( !info )
    {
        return nullptr;
    }

    return info->immutableDevice.data();
}


bool
PartitionCoreModule::createPartitionTable( Device* device, PartitionTable::TableType type )
{
    auto* deviceInfo = infoForDevice( device );
    if ( !deviceInfo || !device )
    {
        cError() << "Cannot create a partition table for an unknown device.";
        return false;
    }

    const bool knownRaidMember = PartitionRaid::isSnapshotMember(
        Calamares::JobQueue::instance() && Calamares::JobQueue::instance()->globalStorage()
            ? Calamares::JobQueue::instance()->globalStorage()->value( "storageRaidSnapshot" ).toList()
            : QVariantList(),
        device->deviceNode() );
    auto* storage = Calamares::JobQueue::instance() ? Calamares::JobQueue::instance()->globalStorage() : nullptr;
    const bool plannedRaidRelease
        = storage && storage->value( "storageDeferredRaidDismantleDisk" ).toString() == device->deviceNode();
    if ( device->type() == Device::Type::SoftwareRAID_Device || device->type() == Device::Type::FakeRAID_Device
         || ( SoftwareRAID::isRaidMember( device->deviceNode() ) && !plannedRaidRelease )
         || SoftwareRAID::isRaidPath( device->deviceNode() ) || ( knownRaidMember && !plannedRaidRelease ) )
    {
        cError() << "Refusing ordinary partition-table creation on RAID device" << device->deviceNode();
        return false;
    }

    const auto firmware = !QDir( QStringLiteral( "/sys/firmware" ) ).exists()
        ? PartitionTablePolicy::FirmwareMode::Unknown
        : ( PartUtils::isEfiSystem() ? PartitionTablePolicy::FirmwareMode::Uefi
                                     : PartitionTablePolicy::FirmwareMode::Bios );
    const auto decision = PartitionTablePolicy::decide( device->capacity(),
                                                        device->totalLogical(),
                                                        device->logicalSize(),
                                                        firmware,
                                                        type );
    if ( !decision.valid )
    {
        cError() << "Refusing partition-table creation on" << device->deviceNode() << ":" << decision.error;
        return false;
    }

    // Creating a partition table wipes all the disk, so there is no need to
    // keep previous changes.
    deviceInfo->forgetChanges();

    OperationHelper helper( partitionModelForDevice( device ), this );
    deviceInfo->makeJob< CreatePartitionTableJob >( type );
    return true;
}

void
PartitionCoreModule::createPartition( Device* device, Partition* partition, PartitionTable::Flags flags )
{
    auto* deviceInfo = infoForDevice( device );
    Q_ASSERT( deviceInfo );

    OperationHelper helper( partitionModelForDevice( device ), this );
    deviceInfo->makeJob< CreatePartitionJob >( partition );

    if ( flags != KPM_PARTITION_FLAG( None ) )
    {
        deviceInfo->makeJob< SetPartFlagsJob >( partition, flags );
        PartitionInfo::setFlags( partition, flags );
    }
}

void
PartitionCoreModule::createVolumeGroup( QString& vgName, QVector< const Partition* > pvList, qint32 peSize )
{
    // Appending '_' character in case of repeated VG name
    while ( hasVGwithThisName( vgName ) )
    {
        vgName.append( '_' );
    }

    LvmDevice* device = new LvmDevice( vgName );
    for ( const Partition* p : pvList )
    {
        device->physicalVolumes() << p;
    }

    DeviceInfo* deviceInfo = new DeviceInfo( device );
    deviceInfo->partitionModel->init( device, osproberEntries() );
    m_deviceModel->addDevice( device );
    m_deviceInfos << deviceInfo;

    deviceInfo->makeJob< CreateVolumeGroupJob >( vgName, pvList, peSize );
    refreshAfterModelChange();
}

void
PartitionCoreModule::resizeVolumeGroup( LvmDevice* device, QVector< const Partition* >& pvList )
{
    auto* deviceInfo = infoForDevice( device );
    Q_ASSERT( deviceInfo );
    deviceInfo->makeJob< ResizeVolumeGroupJob >( device, pvList );
    refreshAfterModelChange();
}

void
PartitionCoreModule::deactivateVolumeGroup( LvmDevice* device )
{
    auto* deviceInfo = infoForDevice( device );
    Q_ASSERT( deviceInfo );

    deviceInfo->isAvailable = false;

    // TODO: this leaks
    DeactivateVolumeGroupJob* job = new DeactivateVolumeGroupJob( device );

    // DeactivateVolumeGroupJob needs to be immediately called
    job->exec();

    refreshAfterModelChange();
}

void
PartitionCoreModule::removeVolumeGroup( LvmDevice* device )
{
    auto* deviceInfo = infoForDevice( device );
    Q_ASSERT( deviceInfo );
    deviceInfo->makeJob< RemoveVolumeGroupJob >( device );
    refreshAfterModelChange();
}

void
PartitionCoreModule::deletePartition( Device* device, Partition* partition )
{
    auto* deviceInfo = infoForDevice( device );
    Q_ASSERT( deviceInfo );

    OperationHelper helper( partitionModelForDevice( device ), this );

    if ( partition->roles().has( PartitionRole::Extended ) )
    {
        // Delete all logical partitions first
        // I am not sure if we can iterate on Partition::children() while
        // deleting them, so let's play it safe and keep our own list.
        QList< Partition* > lst;
        for ( auto childPartition : partition->children() )
        {
            if ( !isPartitionFreeSpace( childPartition ) )
            {
                lst << childPartition;
            }
        }

        for ( auto childPartition : lst )
        {
            deletePartition( device, childPartition );
        }
    }

    if ( partition->state() == KPM_PARTITION_STATE( New ) )
    {
        // Take all the SetPartFlagsJob from the list and delete them
        do
        {
            auto job_ptr = deviceInfo->takeJob< SetPartFlagsJob >( partition );
            if ( job_ptr.data() )
            {
                continue;
            }
        } while ( false );


        // Find matching CreatePartitionJob
        auto job_ptr = deviceInfo->takeJob< CreatePartitionJob >( partition );
        if ( !job_ptr.data() )
        {
            cDebug() << "Failed to find a CreatePartitionJob matching the partition to remove";
            return;
        }
        // Remove it
        if ( !partition->parent()->remove( partition ) )
        {
            cDebug() << "Failed to remove partition from preview";
            return;
        }

        device->partitionTable()->updateUnallocated( *device );
        // The partition is no longer referenced by either a job or the device
        // partition list, so we have to delete it
        delete partition;
    }
    else
    {
        // Remove any PartitionJob on this partition
        do
        {
            auto job_ptr = deviceInfo->takeJob< PartitionJob >( partition );
            if ( job_ptr.data() )
            {
                continue;
            }
        } while ( false );

        deviceInfo->makeJob< DeletePartitionJob >( partition );
    }
}

void
PartitionCoreModule::formatPartition( Device* device, Partition* partition )
{
    auto* deviceInfo = infoForDevice( device );
    Q_ASSERT( deviceInfo );
    OperationHelper helper( partitionModelForDevice( device ), this );
    deviceInfo->makeJob< FormatPartitionJob >( partition );
}

void
PartitionCoreModule::setFilesystemLabel( Device* device, Partition* partition, const QString& newLabel )
{
    if ( newLabel == PartitionInfo::label( partition ) )
    {
        return;
    }

    auto deviceInfo = infoForDevice( device );
    Q_ASSERT( deviceInfo );

    OperationHelper helper( partitionModelForDevice( device ), this );
    PartitionInfo::setLabel( partition, newLabel );
    deviceInfo->takeJob< ChangeFilesystemLabelJob >( partition );
    deviceInfo->makeJob< ChangeFilesystemLabelJob >( partition, newLabel );
}

void
PartitionCoreModule::resizePartition( Device* device, Partition* partition, qint64 first, qint64 last )
{
    auto* deviceInfo = infoForDevice( device );
    Q_ASSERT( deviceInfo );
    OperationHelper helper( partitionModelForDevice( device ), this );
    deviceInfo->makeJob< ResizePartitionJob >( partition, first, last );
}

void
PartitionCoreModule::setPartitionFlags( Device* device, Partition* partition, PartitionTable::Flags flags )
{
    auto* deviceInfo = infoForDevice( device );
    Q_ASSERT( deviceInfo );
    OperationHelper( partitionModelForDevice( device ), this );
    deviceInfo->makeJob< SetPartFlagsJob >( partition, flags );
    PartitionInfo::setFlags( partition, flags );
}

STATICTEST QStringList
findEssentialLVs( const QList< PartitionCoreModule::DeviceInfo* >& infos )
{
    QStringList essentialLV;
    cDebug() << "Checking LVM use on" << infos.count() << "devices";
    for ( const auto* info : infos )
    {
        if ( info->device->type() != Device::Type::LVM_Device )
        {
            continue;
        }

        for ( const auto& j : std::as_const( info->jobs() ) )
        {
            FormatPartitionJob* format = dynamic_cast< FormatPartitionJob* >( j.data() );
            if ( format )
            {
                // device->deviceNode() is /dev/<vg name>
                // partition()->partitionPath() is /dev/<vg name>/<lv>
                const auto* partition = format->partition();
                const QString partPath = partition->partitionPath();
                const QString devicePath = info->device->deviceNode() + '/';
                const bool isLvm = partition->roles().has( PartitionRole::Lvm_Lv );
                if ( isLvm && partPath.startsWith( devicePath ) )
                {
                    cDebug() << Logger::SubEntry << partPath
                             << "is an essential LV filesystem=" << partition->fileSystem().type();
                    QString lvName = partPath.right( partPath.length() - devicePath.length() );
                    essentialLV.append( info->device->name() + '-' + lvName );
                }
            }
        }
    }
    return essentialLV;
}

namespace
{
QString
physicalDiskForRaidMember( const QString& member )
{
    const QString sys = QStringLiteral( "/sys/class/block/" ) + QFileInfo( member ).fileName();
    if ( !QFile::exists( sys + QStringLiteral( "/partition" ) ) )
    {
        return member;
    }
    const QString canonical = QFileInfo( sys ).canonicalFilePath();
    const QString parent = QFileInfo( canonical ).dir().dirName();
    return parent.isEmpty() ? QString() : QStringLiteral( "/dev/" ) + parent;
}

class StoragePlanFailure : public Calamares::Job
{
public:
    explicit StoragePlanFailure( const QString& error ) : m_error( error ) {}
    QString prettyName() const override { return QStringLiteral( "Validate the storage installation plan" ); }
    Calamares::JobResult exec() override
    { return Calamares::JobResult::error( QStringLiteral( "Storage plan cannot be executed." ), m_error ); }
private:
    QString m_error;
};

class DeferredRaidDismantleJob : public Calamares::Job
{
public:
    DeferredRaidDismantleJob( PartitionCoreModule* core, const QString& diskNode )
        : m_core( core )
        , m_diskNode( diskNode )
    {
    }

    QString prettyName() const override
    {
        return QCoreApplication::translate( "DeferredRaidDismantleJob", "Dismantle RAID for %1" ).arg( m_diskNode );
    }

    QString prettyStatusMessage() const override { return prettyName(); }

    Calamares::JobResult exec() override
    {
        auto* queue = Calamares::JobQueue::instance();
        auto* storage = queue ? queue->globalStorage() : nullptr;
        if ( !m_core || !storage )
        {
            return Calamares::JobResult::error(
                QCoreApplication::translate( "DeferredRaidDismantleJob", "The planned RAID operation is unavailable." ) );
        }
        storage->insert( "storageExecutingDeferredRaidDismantle", m_diskNode );
        QString arrayNode;
        QString error;
        const bool ok = m_core->dismantleRaidForDisk( m_diskNode, &arrayNode, &error );
        storage->remove( "storageExecutingDeferredRaidDismantle" );
        if ( !ok )
        {
            return Calamares::JobResult::error(
                QCoreApplication::translate( "DeferredRaidDismantleJob", "The RAID array could not be dismantled." ),
                error );
        }
        storage->insert( "storageDeferredRaidDismantledDisk", m_diskNode );
        return Calamares::JobResult::ok();
    }

private:
    PartitionCoreModule* m_core;
    QString m_diskNode;
};

class DeferredRaid1CreateJob : public Calamares::Job
{
public:
    DeferredRaid1CreateJob( PartitionCoreModule* core, const QVariantMap& plan )
        : m_core( core )
        , m_plan( plan )
    {
    }

    QString prettyName() const override
    {
        return QCoreApplication::translate( "DeferredRaid1CreateJob", "Create the planned RAID1 array" );
    }

    QString prettyStatusMessage() const override { return prettyName(); }

    Calamares::JobResult exec() override
    {
        auto* queue = Calamares::JobQueue::instance();
        auto* storage = queue ? queue->globalStorage() : nullptr;
        if ( !m_core || !storage )
        {
            return Calamares::JobResult::error(
                QCoreApplication::translate( "DeferredRaid1CreateJob", "The planned RAID1 operation is unavailable." ) );
        }
        const QStringList plannedDisks = m_plan.value( "disks" ).toStringList();
        const QVariantMap plannedIdentities = m_plan.value( "diskIdentities" ).toMap();
        for ( const QString& disk : plannedDisks )
        {
            if ( plannedIdentities.value( disk ).toString().isEmpty()
                 || PartitionStorage::stableIdentityForNode( disk ) != plannedIdentities.value( disk ).toString() )
            {
                return Calamares::JobResult::error(
                    QCoreApplication::translate( "DeferredRaid1CreateJob", "A planned RAID1 disk changed: %1" ).arg( disk ) );
            }
        }
        storage->insert( "storageExecutingDeferredRaid1Create", true );
        QString node;
        QString error;
        const bool created = m_core->createRaid1ForDisks( plannedDisks, &node, &error );
        storage->remove( "storageExecutingDeferredRaid1Create" );
        if ( !created )
        {
            return Calamares::JobResult::error(
                QCoreApplication::translate( "DeferredRaid1CreateJob", "The planned RAID1 array could not be created." ),
                error );
        }

        const QString fs = m_plan.value( "filesystem" ).toString().toLower();
        QStringList format;
        if ( fs == QStringLiteral( "ext4" ) ) { format = { QStringLiteral( "mkfs.ext4" ), QStringLiteral( "-F" ), node }; }
        else if ( fs == QStringLiteral( "xfs" ) ) { format = { QStringLiteral( "mkfs.xfs" ), QStringLiteral( "-f" ), node }; }
        else if ( fs == QStringLiteral( "btrfs" ) ) { format = { QStringLiteral( "mkfs.btrfs" ), QStringLiteral( "-f" ), node }; }
        else if ( fs == QStringLiteral( "f2fs" ) ) { format = { QStringLiteral( "mkfs.f2fs" ), QStringLiteral( "-f" ), node }; }
        else
        {
            return Calamares::JobResult::error(
                QCoreApplication::translate( "DeferredRaid1CreateJob", "Unsupported RAID1 root filesystem: %1" ).arg( fs ) );
        }
        const auto formatted = Calamares::System::runCommand( format, std::chrono::seconds( 60 ) );
        if ( formatted.getExitCode() != 0 )
        {
            return Calamares::JobResult::error(
                QCoreApplication::translate( "DeferredRaid1CreateJob", "The RAID1 root filesystem could not be created." ),
                formatted.getOutput().trimmed() );
        }
        Calamares::Partition::sync();

        const QString sys = QStringLiteral( "/sys/class/block/" ) + QFileInfo( QFileInfo( node ).canonicalFilePath() ).fileName();
        const auto read = []( const QString& path )
        {
            QFile file( path );
            return file.open( QIODevice::ReadOnly ) ? QString::fromLocal8Bit( file.readAll() ).trimmed() : QString();
        };
        QVariantMap installPlan;
        installPlan.insert( "devicePath", node );
        installPlan.insert( "uuid", read( sys + QStringLiteral( "/md/uuid" ) ) );
        QVariantMap memberIdentities;
        for ( const auto& name : QDir( sys + QStringLiteral( "/slaves" ) ).entryList( QDir::Dirs | QDir::NoDotAndDotDot ) )
        {
            const QString member = QStringLiteral( "/dev/" ) + name;
            memberIdentities.insert( member, PartitionStorage::stableIdentityForNode( member ) );
        }
        QVariantMap diskTables;
        const QStringList disks = m_plan.value( "disks" ).toStringList();
        for ( const QString& disk : disks )
        {
            QString tableError;
            // createRaid1ForDisks() has just replaced the confirmed disks'
            // partition tables. Promote that verified post-write state before
            // exporting the boot plan; scannedTable() otherwise still returns
            // the pre-install scan baseline and the bootloader correctly
            // rejects the newly-created layout as an external change.
            if ( !PartitionStorage::acceptVerifiedState( disk, &tableError ) )
            {
                return Calamares::JobResult::error(
                    QCoreApplication::translate( "DeferredRaid1CreateJob",
                                                 "The created RAID1 boot layout could not be verified." ),
                    tableError );
            }
            diskTables.insert( disk, PartitionStorage::scannedTable( disk ).toVariantMap() );
        }
        installPlan.insert( "memberIdentities", memberIdentities );
        installPlan.insert( "diskIdentities", m_plan.value( "diskIdentities" ) );
        installPlan.insert( "diskTables", diskTables );
        installPlan.insert( "efiPartitions", m_plan.value( "efiPartitions" ) );
        installPlan.insert( "efiDirectories", m_plan.value( "efiDirectories" ) );
        installPlan.insert( "biosTargets", m_plan.value( "biosTargets" ) );
        if ( installPlan.value( "uuid" ).toString().isEmpty() || memberIdentities.size() != 2 )
        {
            return Calamares::JobResult::error(
                QCoreApplication::translate( "DeferredRaid1CreateJob", "The created RAID1 state could not be verified." ) );
        }
        storage->insert( "storageRaidInstallPlan", installPlan );
        storage->insert( "storageDeferredRaid1CreatedNode", node );
        storage->insert( "storageDeferredRaid1Filesystem", fs );
        return Calamares::JobResult::ok();
    }

private:
    PartitionCoreModule* m_core;
    QVariantMap m_plan;
};

QVariantMap makeRaidInstallPlan( const PartitionCoreModule* core, QString& error )
{
    const auto* root = core->findPartitionByMountPoint( "/" );
    if ( !root ) { return {}; }
    const QString node = root->devicePath();
    const QString sys = "/sys/class/block/" + QFileInfo( QFileInfo( node ).canonicalFilePath() ).fileName();
    if ( !QDir( sys + "/md" ).exists() ) { return {}; }
    if ( root->partitionPath() != node || root->firstSector() != 0
         || !PartitionStorage::scannedTable( node ).isEmpty() )
    { error = "RAID1 requires a direct filesystem on the array; nested partition tables are unsupported."; return {}; }
    const auto read = []( const QString& path )
    {
        QFile file( path );
        return file.open( QIODevice::ReadOnly ) ? QString::fromLocal8Bit( file.readAll() ).trimmed() : QString();
    };
    QVariantMap plan;
    plan.insert( "devicePath", node );
    plan.insert( "uuid", read( sys + "/md/uuid" ) );
    QVariantMap members, disks, diskTables, efiPartitions;
    QStringList biosTargets, efiDirectories;
    const auto hasBiosEmbeddingSpace = []( const QJsonObject& table, const QString& raidMember )
    {
        const auto partitions = table.value( "partitions" ).toArray();
        if ( table.value( "label" ).toString() == "gpt" )
        {
            for ( const auto& entry : partitions )
            {
                const auto partition = entry.toObject();
                if ( partition.value( "type" ).toString().compare(
                         "21686148-6449-6e6f-744e-656564454649", Qt::CaseInsensitive ) == 0
                     && partition.value( "node" ).toString() != raidMember
                     && partition.value( "size" ).toVariant().toLongLong()
                          * table.value( "sectorsize" ).toInt( 512 ) >= 8 * 1024 * 1024 )
                {
                    return true;
                }
            }
        }
        else if ( table.value( "label" ).toString() == "dos" && !partitions.isEmpty() )
        {
            for ( const auto& entry : partitions )
            {
                if ( entry.toObject().value( "start" ).toVariant().toLongLong()
                     * table.value( "sectorsize" ).toInt( 512 ) < 1024 * 1024 )
                {
                    return false;
                }
            }
            return true;
        }
        return false;
    };
    for ( const auto& name : QDir( sys + "/slaves" ).entryList( QDir::Dirs | QDir::NoDotAndDotDot ) )
    {
        const QString member = "/dev/" + name;
        members.insert( member, PartitionStorage::stableIdentityForNode( member ) );
        const QString memberSys = "/sys/class/block/" + name;
        const bool memberIsPartition = QFile::exists( memberSys + "/partition" );
        const QString disk = memberIsPartition
            ? "/dev/" + QFileInfo( QFileInfo( memberSys ).canonicalFilePath() ).dir().dirName()
            : member;
        const QString identity = PartitionStorage::stableIdentityForNode( disk );
        if ( disks.contains( disk ) || identity.isEmpty() || disks.values().contains( identity )
             || ( memberIsPartition && !PartitionStorage::validatePlannedDevice( disk, &error ) ) )
        { if ( error.isEmpty() ) { error = "RAID1 boot disks must have distinct verified identities."; } return {}; }
        disks.insert( disk, identity );
        const auto table = PartitionStorage::scannedTable( disk );
        if ( !PartUtils::isEfiSystem() )
        {
            if ( hasBiosEmbeddingSpace( table, member ) )
            {
                biosTargets.append( disk );
                diskTables.insert( disk, table.toVariantMap() );
            }
        }
        else
        {
            QString mount;
            for ( const auto* esp : core->efiSystemPartitions() )
            {
                if ( esp->devicePath() == disk && esp->partitionPath() != member
                     && esp->fileSystem().type() == FileSystem::Fat32
                     && ( esp->activeFlags() & KPM_PARTITION_FLAG_ESP )
                     && !PartitionInfo::mountPoint( esp ).isEmpty() )
                {
                    if ( !mount.isEmpty() ) { error = "Multiple ESPs selected on " + disk; return {}; }
                    mount = PartitionInfo::mountPoint( esp );
                    efiPartitions.insert( mount, esp->partitionPath() );
                }
            }
            if ( mount.isEmpty() || efiDirectories.contains( mount ) || table.value( "label" ).toString() != "gpt" )
            { error = "Every RAID1 member disk needs an independently mounted GPT ESP."; return {}; }
            efiDirectories.append( mount );
        }
    }
    if ( !PartUtils::isEfiSystem() && biosTargets.size() != disks.size() )
    {
        // Whole-disk md members cannot also contain an independent GRUB BIOS
        // embedding area. Honour the explicit boot-loader disk selected in the
        // UI when it provides a verified embedding area (for example /dev/sda
        // while the root filesystem lives on /dev/md126).
        const QString bootDisk = core->bootLoaderInstallPath();
        const QString identity = PartitionStorage::stableIdentityForNode( bootDisk );
        const auto table = PartitionStorage::scannedTable( bootDisk );
        if ( bootDisk.isEmpty() || identity.isEmpty() || !hasBiosEmbeddingSpace( table, QString() )
             || !PartitionStorage::validatePlannedDevice( bootDisk, &error ) )
        {
            if ( error.isEmpty() )
            {
                error = "RAID1 needs either bootable member disks or an explicitly selected BIOS boot disk.";
            }
            return {};
        }
        disks.insert( bootDisk, identity );
        diskTables.insert( bootDisk, table.toVariantMap() );
        biosTargets = { bootDisk };
    }
    plan.insert( "memberIdentities", members );
    plan.insert( "diskIdentities", disks );
    plan.insert( "diskTables", diskTables );
    plan.insert( "efiPartitions", efiPartitions );
    plan.insert( "biosTargets", biosTargets );
    plan.insert( "efiDirectories", efiDirectories );
    if ( !PartitionStorage::validatePlannedDevice( node, &error ) || !PartitionStorage::validateRaidState( plan, &error ) )
    { return {}; }
    return plan;
}
}

bool
PartitionCoreModule::validateRaidInstallation( QString* error ) const
{
    QString reason;
    const QVariantMap plan = makeRaidInstallPlan( this, reason );
    if ( plan.isEmpty() )
    {
        if ( reason.isEmpty() )
        {
            reason = QStringLiteral( "No direct RAID1 root filesystem is selected." );
        }
        if ( error )
        {
            *error = reason;
        }
        return false;
    }
    return true;
}

bool
PartitionCoreModule::dismantleRaidForDisk( const QString& diskNode,
                                           QString* arrayNode,
                                           QString* error,
                                           bool deferUntilInstall )
{
    auto fail = [ error ]( const QString& reason )
    {
        if ( error )
        {
            *error = reason;
        }
        return false;
    };
    auto* queue = Calamares::JobQueue::instance();
    auto* storage = queue ? queue->globalStorage() : nullptr;
    const bool executingDeferred
        = storage && storage->value( "storageExecutingDeferredRaidDismantle" ).toString() == diskNode;
    const bool executingRaid1Create = storage && storage->value( "storageExecutingDeferredRaid1Create" ).toBool();
    if ( isDirty() && !executingDeferred && !executingRaid1Create )
    {
        return fail( QStringLiteral( "Discard pending partition changes before dismantling RAID." ) );
    }
    if ( !queue || !storage || ( queue->isRunning() && !executingDeferred && !executingRaid1Create ) )
    {
        return fail( QStringLiteral( "The storage state is busy or unavailable." ) );
    }

    QVariantMap selected;
    if ( executingDeferred )
    {
        selected = storage->value( "storageDeferredRaidDismantle" ).toMap();
        if ( selected.value( "diskNode" ).toString() != diskNode )
        {
            return fail( QStringLiteral( "The deferred RAID target does not match the confirmed disk." ) );
        }
    }
    const QVariantList snapshot
        = executingDeferred ? QVariantList() : storage->value( "storageRaidSnapshot" ).toList();
    for ( const QVariant& entry : snapshot )
    {
        const QVariantMap array = entry.toMap();
        if ( !array.value( "supportedNativeRaid1" ).toBool() )
        {
            continue;
        }
        for ( const QString& member : array.value( "members" ).toStringList() )
        {
            if ( physicalDiskForRaidMember( member ) == diskNode )
            {
                if ( !selected.isEmpty() )
                {
                    return fail( QStringLiteral( "The selected disk belongs to more than one RAID array." ) );
                }
                selected = array;
                break;
            }
        }
    }
    if ( selected.isEmpty() )
    {
        QString imsmReason;
        selected = PartitionRaid::singleDiskImsmReleasePlan( snapshot, diskNode, &imsmReason );
        if ( selected.isEmpty() )
        {
            return fail( QStringLiteral( "The selected disk is not a supported RAID release target. " ) + imsmReason );
        }
    }

    const QString node = selected.value( "devicePath" ).toString();
    if ( queue->globalStorage()->value( "storageInstallerCreatedRaid" ).toString() == node )
    {
        queue->globalStorage()->remove( "storageInstallerCreatedRaid" );
    }
    QVariantMap plan = selected.value( "imsmSingleDiskRelease" ).toBool() ? selected : QVariantMap {};
    const bool imsmRelease = selected.value( "imsmSingleDiskRelease" ).toBool();
    plan.insert( "devicePath", node );
    plan.insert( "uuid", selected.value( "uuid" ) );
    const QStringList members = selected.value( "members" ).toStringList();
    QVariantMap identities = selected.value( "memberIdentities" ).toMap();
    for ( const QString& member : members )
    {
        if ( !identities.contains( member ) )
        {
            const QString identity = PartitionStorage::stableIdentityForNode( member );
            if ( identity.isEmpty() )
            {
                return fail( QStringLiteral( "A RAID member has no stable identity: " ) + member );
            }
            identities.insert( member, identity );
        }
    }
    plan.insert( "members", members );
    plan.insert( "memberIdentities", identities );
    QString reason;
    if ( imsmRelease )
    {
        const QString identity = PartitionStorage::stableIdentityForNode( diskNode );
        if ( identity.isEmpty() || !PartitionStorage::validateWholeDiskErase( diskNode, &reason ) )
        {
            return fail( reason.isEmpty() ? QStringLiteral( "The selected IMSM member has no stable identity." ) : reason );
        }
        if ( executingDeferred )
        {
            if ( selected.value( "diskIdentity" ).toString() != identity )
            {
                return fail( QStringLiteral( "The selected IMSM member identity changed before installation." ) );
            }
            const QVariantList current = currentSoftwareRaidSnapshot( &reason );
            const QVariantMap actual = PartitionRaid::singleDiskImsmReleasePlan( current, diskNode, &reason );
            if ( actual.isEmpty()
                 || actual.value( "stopNodes" ).toStringList() != selected.value( "stopNodes" ).toStringList() )
            {
                return fail( reason.isEmpty() ? QStringLiteral( "The IMSM topology changed before installation." ) : reason );
            }
        }
        else
        {
            plan.insert( "diskIdentity", identity );
        }
    }
    else if ( !PartitionStorage::validateRaidState( plan, &reason )
              || !PartitionStorage::verifyUnused( { node }, &reason ) )
    {
        return fail( reason );
    }

    if ( deferUntilInstall )
    {
        plan.insert( "diskNode", diskNode );
        storage->insert( "storageDeferredRaidDismantle", plan );
        storage->insert( "storageDeferredRaidDismantleDisk", diskNode );
        storage->remove( "storageDeferredRaidDismantledDisk" );
        if ( arrayNode )
        {
            *arrayNode = node;
        }
        return true;
    }

    const QStringList stopNodes = imsmRelease ? plan.value( "stopNodes" ).toStringList() : QStringList { node };
    for ( const QString& stopNode : stopNodes )
    {
        const auto stopped
            = Calamares::System::runCommand( { "mdadm", "--stop", stopNode }, std::chrono::seconds( 15 ) );
        if ( stopped.getExitCode() != 0 )
        {
            return fail( QStringLiteral( "Could not stop %1: %2" ).arg( stopNode, stopped.getOutput().trimmed() ) );
        }
        Calamares::Partition::sync();
    }
    for ( const QString& member : members )
    {
        if ( PartitionStorage::stableIdentityForNode( member ) != identities.value( member ).toString()
             || !PartitionStorage::verifyUnused( { member }, &reason ) )
        {
            return fail( QStringLiteral( "RAID was stopped, but a member could not be revalidated: %1. %2" )
                             .arg( member, reason ) );
        }
        const auto cleared = Calamares::System::runCommand(
            { "mdadm", "--zero-superblock", member }, std::chrono::seconds( 15 ) );
        if ( cleared.getExitCode() != 0 )
        {
            return fail( QStringLiteral( "RAID was stopped, but metadata could not be cleared on %1: %2" )
                             .arg( member, cleared.getOutput().trimmed() ) );
        }
    }
    Calamares::Partition::sync();
    if ( arrayNode )
    {
        *arrayNode = node;
    }
    return true;
}

bool
PartitionCoreModule::createRaid1ForDisks( const QStringList& requestedDisks,
                                          QString* arrayNode,
                                          QString* error,
                                          bool deferUntilInstall )
{
    auto fail = [ error ]( const QString& reason )
    {
        if ( error )
        {
            *error = reason;
        }
        return false;
    };
    QStringList disks = requestedDisks;
    disks.removeDuplicates();
    if ( disks.size() != 2 )
    {
        return fail( QStringLiteral( "RAID1 creation requires exactly two different physical disks." ) );
    }
    auto* queue = Calamares::JobQueue::instance();
    auto* storage = queue ? queue->globalStorage() : nullptr;
    const bool executingDeferred = storage && storage->value( "storageExecutingDeferredRaid1Create" ).toBool();
    if ( isDirty() && !executingDeferred )
    {
        return fail( QStringLiteral( "Discard pending partition changes before creating RAID1." ) );
    }
    if ( !queue || !storage || ( queue->isRunning() && !executingDeferred ) )
    {
        return fail( QStringLiteral( "The storage state is busy or unavailable." ) );
    }

    QVariantMap identities;
    qint64 smallestCapacity = std::numeric_limits< qint64 >::max();
    for ( const QString& disk : std::as_const( disks ) )
    {
        const QModelIndex index = deviceModel()->indexForDeviceNode( disk );
        Device* device = index.isValid() ? deviceModel()->deviceForIndex( index ) : nullptr;
        QString reason;
        if ( !device || device->type() != Device::Type::Disk_Device
             || !PartitionStorage::validatePlannedDevice( disk, &reason ) )
        {
            return fail( reason.isEmpty() ? QStringLiteral( "A selected RAID1 member is not a verified physical disk: " ) + disk
                                          : reason );
        }
        const QString identity = PartitionStorage::stableIdentity( device );
        if ( identity.isEmpty() || identities.values().contains( identity ) )
        {
            return fail( QStringLiteral( "The two RAID1 member disks do not have distinct stable identities." ) );
        }
        identities.insert( disk, identity );
        smallestCapacity = qMin( smallestCapacity, device->capacity() );
    }
    const qint64 bootReserve = PartUtils::isEfiSystem() ? 513LL * 1024 * 1024 : 9LL * 1024 * 1024;
    const qint64 required = Calamares::GiBtoBytes( queue->globalStorage()->value( "requiredStorageGiB" ).toDouble() );
    if ( smallestCapacity <= bootReserve || smallestCapacity - bootReserve < required )
    {
        return fail( QStringLiteral( "The smaller selected disk is too small for the boot partitions and required installation size." ) );
    }

    const QVariantList snapshot = storage->value( "storageRaidSnapshot" ).toList();
    for ( const QVariant& entry : snapshot )
    {
        const QVariantMap array = entry.toMap();
        bool touched = false;
        for ( const QString& member : array.value( "members" ).toStringList() )
        {
            touched = touched || disks.contains( physicalDiskForRaidMember( member ) );
        }
        if ( touched && !array.value( "supportedNativeRaid1" ).toBool() )
        {
            return fail( QStringLiteral( "A selected disk belongs to a RAID array that cannot be safely dismantled." ) );
        }
    }
    if ( deferUntilInstall )
    {
        QVariantMap plan;
        plan.insert( "disks", disks );
        plan.insert( "diskIdentities", identities );
        plan.insert( "filesystem", storage->value( "storageDeferredRaid1FilesystemChoice" ).toString() );
        if ( plan.value( "filesystem" ).toString().isEmpty() )
        {
            plan.insert( "filesystem", QStringLiteral( "ext4" ) );
        }
        const auto partitionPath = []( const QString& disk, int number )
        {
            return disk + ( !disk.isEmpty() && disk.back().isDigit() ? QStringLiteral( "p" ) : QString() )
                + QString::number( number );
        };
        QVariantMap efiPartitions;
        QStringList efiDirectories;
        if ( PartUtils::isEfiSystem() )
        {
            efiDirectories = { QStringLiteral( "/boot/efi" ), QStringLiteral( "/boot/efi2" ) };
            efiPartitions.insert( efiDirectories.at( 0 ), partitionPath( disks.at( 0 ), 1 ) );
            efiPartitions.insert( efiDirectories.at( 1 ), partitionPath( disks.at( 1 ), 1 ) );
        }
        plan.insert( "efiPartitions", efiPartitions );
        plan.insert( "efiDirectories", efiDirectories );
        plan.insert( "biosTargets", PartUtils::isEfiSystem() ? QStringList() : disks );
        storage->insert( "storageDeferredRaid1Create", plan );
        storage->remove( "storageDeferredRaidDismantle" );
        storage->remove( "storageDeferredRaidDismantleDisk" );
        storage->remove( "storageDeferredRaid1CreatedNode" );
        if ( arrayNode ) { arrayNode->clear(); }
        return true;
    }

    // Stop each complete RAID1 touched by either selected disk once. This also
    // clears the old member metadata before new partition tables are written.
    QSet< QString > releasedArrays;
    for ( const QVariant& entry : snapshot )
    {
        const QVariantMap array = entry.toMap();
        QString selectedDisk;
        for ( const QString& member : array.value( "members" ).toStringList() )
        {
            const QString disk = physicalDiskForRaidMember( member );
            if ( disks.contains( disk ) )
            {
                selectedDisk = disk;
                break;
            }
        }
        if ( selectedDisk.isEmpty() )
        {
            continue;
        }
        if ( !array.value( "supportedNativeRaid1" ).toBool() )
        {
            return fail( QStringLiteral( "A selected disk belongs to a RAID array that cannot be safely dismantled." ) );
        }
        const QString oldArray = array.value( "devicePath" ).toString();
        if ( releasedArrays.contains( oldArray ) )
        {
            continue;
        }
        QString released;
        QString reason;
        if ( !dismantleRaidForDisk( selectedDisk, &released, &reason ) )
        {
            return fail( reason );
        }
        releasedArrays.insert( released );
    }

    auto run = [ &fail ]( const QStringList& command, const QString& description )
    {
        const auto result = Calamares::System::runCommand( command, std::chrono::seconds( 30 ) );
        if ( result.getExitCode() != 0 )
        {
            return fail( description + QStringLiteral( ": " ) + result.getOutput().trimmed() );
        }
        return true;
    };
    const auto partitionPath = []( const QString& disk, int number )
    {
        return disk + ( !disk.isEmpty() && disk.back().isDigit() ? QStringLiteral( "p" ) : QString() )
            + QString::number( number );
    };

    QStringList raidMembers;
    QStringList espPartitions;
    for ( const QString& disk : std::as_const( disks ) )
    {
        if ( PartitionStorage::stableIdentityForNode( disk ) != identities.value( disk ).toString() )
        {
            return fail( QStringLiteral( "A selected RAID1 disk changed before partitioning: " ) + disk );
        }
        QString reason;
        if ( !PartitionStorage::verifyUnused( { disk }, &reason ) )
        {
            return fail( reason );
        }
        if ( !run( { QStringLiteral( "wipefs" ), QStringLiteral( "--all" ), disk },
                   QStringLiteral( "Could not clear old signatures on " ) + disk ) )
        {
            return false;
        }
        QStringList parted { QStringLiteral( "parted" ), QStringLiteral( "--script" ), QStringLiteral( "--align" ),
                             QStringLiteral( "optimal" ), disk, QStringLiteral( "mklabel" ), QStringLiteral( "gpt" ) };
        if ( PartUtils::isEfiSystem() )
        {
            parted << QStringLiteral( "mkpart" ) << QStringLiteral( "ESP" ) << QStringLiteral( "fat32" )
                   << QStringLiteral( "1MiB" ) << QStringLiteral( "513MiB" ) << QStringLiteral( "set" )
                   << QStringLiteral( "1" ) << QStringLiteral( "esp" ) << QStringLiteral( "on" )
                   << QStringLiteral( "mkpart" ) << QStringLiteral( "RAID1" ) << QStringLiteral( "513MiB" )
                   << QStringLiteral( "100%" ) << QStringLiteral( "set" ) << QStringLiteral( "2" )
                   << QStringLiteral( "raid" ) << QStringLiteral( "on" );
            espPartitions.append( partitionPath( disk, 1 ) );
            raidMembers.append( partitionPath( disk, 2 ) );
        }
        else
        {
            parted << QStringLiteral( "mkpart" ) << QStringLiteral( "BIOS-BOOT" ) << QStringLiteral( "1MiB" )
                   << QStringLiteral( "9MiB" ) << QStringLiteral( "set" ) << QStringLiteral( "1" )
                   << QStringLiteral( "bios_grub" ) << QStringLiteral( "on" ) << QStringLiteral( "mkpart" )
                   << QStringLiteral( "RAID1" ) << QStringLiteral( "9MiB" ) << QStringLiteral( "100%" )
                   << QStringLiteral( "set" ) << QStringLiteral( "2" ) << QStringLiteral( "raid" )
                   << QStringLiteral( "on" );
            raidMembers.append( partitionPath( disk, 2 ) );
        }
        if ( !run( parted, QStringLiteral( "Could not create the RAID1 boot layout on " ) + disk ) )
        {
            return false;
        }
    }
    if ( !run( { QStringLiteral( "udevadm" ), QStringLiteral( "settle" ), QStringLiteral( "--timeout=15" ) },
               QStringLiteral( "udev did not finish creating RAID member devices" ) ) )
    {
        return false;
    }
    for ( int attempt = 0; attempt < 100; ++attempt )
    {
        bool ready = true;
        for ( const QString& member : std::as_const( raidMembers ) )
        {
            ready = ready && QFileInfo::exists( member );
        }
        for ( const QString& esp : std::as_const( espPartitions ) )
        {
            ready = ready && QFileInfo::exists( esp );
        }
        if ( ready )
        {
            break;
        }
        QThread::msleep( 100 );
    }
    for ( const QString& member : std::as_const( raidMembers ) )
    {
        if ( !QFileInfo::exists( member )
             || !run( { QStringLiteral( "wipefs" ), QStringLiteral( "--all" ), member },
                      QStringLiteral( "Could not prepare RAID member " ) + member ) )
        {
            return false;
        }
    }
    for ( const QString& esp : std::as_const( espPartitions ) )
    {
        if ( !QFileInfo::exists( esp )
             || !run( { QStringLiteral( "mkfs.fat" ), QStringLiteral( "-F" ), QStringLiteral( "32" ), esp },
                      QStringLiteral( "Could not format EFI System Partition " ) + esp ) )
        {
            return false;
        }
    }

    QString node;
    for ( int number = 127; number >= 0; --number )
    {
        const QString candidate = QStringLiteral( "/dev/md" ) + QString::number( number );
        if ( !QFileInfo::exists( candidate ) && !QFileInfo::exists( QStringLiteral( "/sys/class/block/md" ) + QString::number( number ) ) )
        {
            node = candidate;
            break;
        }
    }
    if ( node.isEmpty() )
    {
        return fail( QStringLiteral( "No unused software RAID device name is available." ) );
    }
    if ( !run( { QStringLiteral( "mdadm" ), QStringLiteral( "--create" ), node, QStringLiteral( "--run" ),
                QStringLiteral( "--force" ), QStringLiteral( "--assume-clean" ), QStringLiteral( "--metadata=1.2" ),
                QStringLiteral( "--level=1" ), QStringLiteral( "--raid-devices=2" ),
                raidMembers.at( 0 ), raidMembers.at( 1 ) },
               QStringLiteral( "Could not create RAID1" ) ) )
    {
        return false;
    }
    Calamares::Partition::sync();
    if ( !run( { QStringLiteral( "udevadm" ), QStringLiteral( "settle" ), QStringLiteral( "--timeout=15" ) },
               QStringLiteral( "udev did not finish creating the RAID1 device" ) ) )
    {
        return false;
    }
    if ( !QFileInfo::exists( node ) )
    {
        return fail( QStringLiteral( "RAID1 was created, but its device node did not appear: " ) + node );
    }
    if ( arrayNode )
    {
        *arrayNode = node;
    }
    storage->insert( "storageInstallerCreatedRaid", node );
    return true;
}

bool
PartitionCoreModule::hasPendingResizeJobs() const
{
    return hasPendingResizeJobs( nullptr );
}

bool
PartitionCoreModule::hasPendingResizeJobs( const Partition* partition ) const
{
    for ( const auto* info : m_deviceInfos )
    {
        for ( const auto& job : info->jobs() )
        {
            const auto* resize = qobject_cast< const ResizePartitionJob* >( job.data() );
            if ( resize && ( !partition || resize->partition() == partition || resize->partition()->parent() == partition ) )
            {
                return true;
            }
        }
    }
    return false;
}

Calamares::JobList
PartitionCoreModule::jobs( const Config* config ) const
{
    Calamares::JobList lst;
    QList< Device* > devices;
    QString planError;
    auto* storage = Calamares::JobQueue::instance()->globalStorage();
    const QVariantMap deferredRaid1Create = storage->value( "storageDeferredRaid1Create" ).toMap();
    const QVariantMap raidPlan = deferredRaid1Create.isEmpty() ? makeRaidInstallPlan( this, planError ) : QVariantMap();
    if ( !raidPlan.isEmpty() )
    {
        const QString rootNode = raidPlan.value( "devicePath" ).toString();
        const auto bootDisks = raidPlan.value( "diskIdentities" ).toMap();
        const auto espNodes = raidPlan.value( "efiPartitions" ).toMap().values();
        for ( const auto* info : m_deviceInfos )
        {
            const QString node = info->device->deviceNode();
            if ( node != rootNode && !bootDisks.contains( node ) ) { continue; }
            for ( const auto& job : info->jobs() )
            {
                auto* format = qobject_cast< FormatPartitionJob* >( job.data() );
                if ( !format || ( node != rootNode && !espNodes.contains( format->partition()->partitionPath() ) ) )
                { planError = "RAID1 installation may only format its direct root filesystem and the explicitly selected ESPs."; }
            }
        }
    }
    storage->insert( "storageRaidInstallPlan", raidPlan );
    if ( !planError.isEmpty() )
    {
        lst << Calamares::job_ptr( new StoragePlanFailure( planError ) );
        return lst;
    }

#ifdef DEBUG_PARTITION_UNSAFE
#ifdef DEBUG_PARTITION_BAIL_OUT
    cDebug() << "Unsafe partitioning is enabled.";
    cDebug() << Logger::SubEntry << "it has been lamed, and will fail.";
    lst << Calamares::job_ptr( new Calamares::FailJob( QStringLiteral( "Partition" ) ) );
#else
    cWarning() << "Unsafe partitioning is enabled.";
    cWarning() << Logger::SubEntry << "the unsafe actions will be executed.";
#endif
#endif

    // The automountControl job goes in the list twice: the first
    //   time it runs, it disables automount and remembers the old setting
    //   for automount; the second time it restores that old setting.
    Calamares::job_ptr automountControl( new AutoMountManagementJob( true /* disable automount */ ) );
    lst << automountControl;
    lst << Calamares::job_ptr( new ClearTempMountsJob() );

    if ( !deferredRaid1Create.isEmpty() )
    {
        if ( config->installChoice() != Config::Erase || deferredRaid1Create.value( "disks" ).toStringList().size() != 2 )
        {
            lst << Calamares::job_ptr(
                new StoragePlanFailure( QStringLiteral( "A deferred RAID1 creation requires two-disk erase mode." ) ) );
            return lst;
        }
        lst << Calamares::job_ptr(
            new DeferredRaid1CreateJob( const_cast< PartitionCoreModule* >( this ), deferredRaid1Create ) );
    }

    const QVariantMap deferredRaidDismantle = storage->value( "storageDeferredRaidDismantle" ).toMap();
    if ( !deferredRaidDismantle.isEmpty() )
    {
        const QString diskNode = deferredRaidDismantle.value( "diskNode" ).toString();
        if ( config->installChoice() != Config::Erase || diskNode.isEmpty() )
        {
            lst << Calamares::job_ptr(
                new StoragePlanFailure( QStringLiteral( "A deferred RAID dismantle requires single-disk erase mode." ) ) );
            return lst;
        }
        if ( deferredRaidDismantle.value( "imsmSingleDiskRelease" ).toBool() )
        {
            const QString releaseNode = deferredRaidDismantle.value( "releaseNode" ).toString();
            const QStringList stopNodes = deferredRaidDismantle.value( "stopNodes" ).toStringList();
            if ( releaseNode.isEmpty() || stopNodes.size() != 2 || stopNodes.constFirst() != releaseNode )
            {
                lst << Calamares::job_ptr(
                    new StoragePlanFailure( QStringLiteral( "The deferred IMSM release plan is incomplete." ) ) );
                return lst;
            }
            auto* releaseJob = new ClearMountsJob( releaseNode );
            releaseJob->setImsmReleasePlan( deferredRaidDismantle );
            lst << Calamares::job_ptr( releaseJob );
        }
        lst << Calamares::job_ptr(
            new DeferredRaidDismantleJob( const_cast< PartitionCoreModule* >( this ), diskNode ) );
    }

#ifdef DEBUG_PARTITION_SKIP
    cWarning() << "Partitioning actions are skipped.";
#else
    const QStringList essentialMounts = findEssentialLVs( m_deviceInfos ) + config->essentialMounts();

    for ( const auto* info : m_deviceInfos )
    {
        if ( info->isDirty() )
        {
            auto* job = new ClearMountsJob( info->device.data() );
            job->setMapperExceptions( essentialMounts );
            bool wholeDevice = false;
            QStringList affected;
            for ( const auto& operation : info->jobs() )
            {
                if ( qobject_cast< CreatePartitionTableJob* >( operation.data() ) ) { wholeDevice = true; }
                else if ( auto* partitionJob = qobject_cast< PartitionJob* >( operation.data() ) )
                {
                    if ( !partitionJob->originalPath().isEmpty() ) { affected.append( partitionJob->originalPath() ); }
                }
                else { wholeDevice = true; }
            }
            if ( !wholeDevice ) { job->setAffectedPaths( affected ); }
            lst << Calamares::job_ptr( job );
        }
    }
#endif

    for ( const auto* info : m_deviceInfos )
    {
#ifdef DEBUG_PARTITION_SKIP
        cWarning() << Logger::SubEntry << "Skipping jobs for" << info->device.data()->deviceNode();
#else
        lst << info->jobs();
#endif
        devices << info->device.data();
    }
    lst << Calamares::job_ptr( new FillGlobalStorageJob( config, devices, m_bootLoaderInstallPath ) );
    lst << automountControl;

    return lst;
}

bool
PartitionCoreModule::hasRootMountPoint() const
{
    auto* queue = Calamares::JobQueue::instance();
    auto* storage = queue ? queue->globalStorage() : nullptr;
    return m_hasRootMountPoint || ( storage && !storage->value( "storageDeferredRaid1Create" ).toMap().isEmpty() );
}

QList< Partition* >
PartitionCoreModule::efiSystemPartitions() const
{
    return m_efiSystemPartitions;
}

QVector< const Partition* >
PartitionCoreModule::lvmPVs() const
{
    return m_lvmPVs;
}

bool
PartitionCoreModule::hasVGwithThisName( const QString& name ) const
{
    auto condition = [ name ]( DeviceInfo* d )
    { return dynamic_cast< LvmDevice* >( d->device.data() ) && d->device.data()->name() == name; };

    return std::find_if( m_deviceInfos.begin(), m_deviceInfos.end(), condition ) != m_deviceInfos.end();
}

bool
PartitionCoreModule::isInVG( const Partition* partition ) const
{
    auto condition = [ partition ]( DeviceInfo* d )
    {
        LvmDevice* vg = dynamic_cast< LvmDevice* >( d->device.data() );
        return vg && vg->physicalVolumes().contains( partition );
    };

    return std::find_if( m_deviceInfos.begin(), m_deviceInfos.end(), condition ) != m_deviceInfos.end();
}

void
PartitionCoreModule::dumpQueue() const
{
    cDebug() << "# Queue:";
    for ( auto info : m_deviceInfos )
    {
        cDebug() << Logger::SubEntry << "## Device:" << info->device->deviceNode();
        for ( const auto& job : info->jobs() )
        {
            cDebug() << Logger::SubEntry << "-" << job->metaObject()->className();
        }
    }
}


const OsproberEntryList
PartitionCoreModule::osproberEntries() const
{
    return m_osproberLines;
}

void
PartitionCoreModule::refreshPartition( Device* device, Partition* )
{
    // Keep it simple for now: reset the model. This can be improved to cause
    // the model to Q_EMIT dataChanged() for the affected row instead, avoiding
    // the loss of the current selection.
    auto model = partitionModelForDevice( device );
    Q_ASSERT( model );
    OperationHelper helper( model, this );
}

void
PartitionCoreModule::refreshAfterModelChange()
{
    updateHasRootMountPoint();
    updateIsDirty();
    m_bootLoaderModel->update();

    scanForLVMPVs();

    //FIXME: this should be removed in favor of
    //       proper KPM support for EFI
    if ( PartUtils::isEfiSystem() )
    {
        scanForEfiSystemPartitions();
    }
}

void
PartitionCoreModule::updateHasRootMountPoint()
{
    bool oldValue = m_hasRootMountPoint;
    m_hasRootMountPoint = findPartitionByMountPoint( "/" );

    if ( oldValue != m_hasRootMountPoint )
    {
        hasRootMountPointChanged( m_hasRootMountPoint );
    }
}

void
PartitionCoreModule::updateIsDirty()
{
    bool oldValue = m_isDirty;
    m_isDirty = false;
    for ( auto info : m_deviceInfos )
    {
        if ( info->isDirty() )
        {
            m_isDirty = true;
            break;
        }
    }
    if ( oldValue != m_isDirty )
    {
        isDirtyChanged( m_isDirty );
    }
    const bool pendingResize = hasPendingResizeJobs();
    if ( m_hadPendingResizeJobs != pendingResize )
    {
        m_hadPendingResizeJobs = pendingResize;
        Q_EMIT pendingResizeJobsChanged( pendingResize );
    }
}

void
PartitionCoreModule::scanForEfiSystemPartitions()
{
    const bool wasEmpty = m_efiSystemPartitions.isEmpty();

    m_efiSystemPartitions.clear();

    QList< Device* > devices;
    for ( int row = 0; row < deviceModel()->rowCount(); ++row )
    {
        Device* device = deviceModel()->deviceForIndex( deviceModel()->index( row ) );
        devices.append( device );
    }

    QList< Partition* > efiSystemPartitions = Calamares::Partition::findPartitions( devices, PartUtils::isEfiBootable );

    if ( efiSystemPartitions.isEmpty() )
    {
        cWarning() << "system is EFI but no EFI system partitions found.";
    }
    else if ( wasEmpty )
    {
        // But it isn't empty anymore, so whatever problem has been solved
        cDebug() << "system is EFI and new EFI system partition has been found.";
    }

    m_efiSystemPartitions = efiSystemPartitions;
}

void
PartitionCoreModule::scanForLVMPVs()
{
    m_lvmPVs.clear();

    QList< Device* > physicalDevices;
    QList< LvmDevice* > vgDevices;

    for ( DeviceInfo* deviceInfo : m_deviceInfos )
    {
        if ( deviceInfo->device.data()->type() == Device::Type::Disk_Device )
        {
            physicalDevices << deviceInfo->device.data();
        }
        else if ( deviceInfo->device.data()->type() == Device::Type::LVM_Device )
        {
            LvmDevice* device = dynamic_cast< LvmDevice* >( deviceInfo->device.data() );

            // Restoring physical volume list
            device->physicalVolumes().clear();

            vgDevices << device;
        }
    }

    VolumeManagerDevice::scanDevices( physicalDevices );
    for ( auto p : LVM::pvList::list() )
    {
        m_lvmPVs << p.partition().data();

        for ( LvmDevice* device : vgDevices )
        {
            if ( p.vgName() == device->name() )
            {
                // Adding scanned VG to PV list
                device->physicalVolumes() << p.partition();
                break;
            }
        }
    }

    for ( DeviceInfo* d : m_deviceInfos )
    {
        for ( const auto& job : d->jobs() )
        {
            // Including new LVM PVs
            CreatePartitionJob* partJob = dynamic_cast< CreatePartitionJob* >( job.data() );
            if ( partJob )
            {
                Partition* p = partJob->partition();

                if ( p->fileSystem().type() == FileSystem::Type::Lvm2_PV )
                {
                    m_lvmPVs << p;
                }
                else if ( p->fileSystem().type() == FileSystem::Type::Luks )
                {
                    // Encrypted LVM PVs
                    FileSystem* innerFS = static_cast< const FS::luks* >( &p->fileSystem() )->innerFS();

                    if ( innerFS && innerFS->type() == FileSystem::Type::Lvm2_PV )
                    {
                        m_lvmPVs << p;
                    }
                }
                else if ( p->fileSystem().type() == FileSystem::Type::Luks2 )
                {
                    // Encrypted LVM PVs
                    FileSystem* innerFS = static_cast< const FS::luks* >( &p->fileSystem() )->innerFS();

                    if ( innerFS && innerFS->type() == FileSystem::Type::Lvm2_PV )
                    {
                        m_lvmPVs << p;
                    }
                }
            }
        }
    }
}

PartitionCoreModule::DeviceInfo*
PartitionCoreModule::infoForDevice( const Device* device ) const
{
    for ( auto it = m_deviceInfos.constBegin(); it != m_deviceInfos.constEnd(); ++it )
    {
        if ( ( *it )->device.data() == device )
        {
            return *it;
        }
        if ( ( *it )->immutableDevice.data() == device )
        {
            return *it;
        }
    }
    return nullptr;
}

Partition*
PartitionCoreModule::findPartitionByMountPoint( const QString& mountPoint ) const
{
    for ( auto deviceInfo : m_deviceInfos )
    {
        Device* device = deviceInfo->device.data();
        for ( auto it = PartitionIterator::begin( device ); it != PartitionIterator::end( device ); ++it )
        {
            if ( PartitionInfo::mountPoint( *it ) == mountPoint )
            {
                return *it;
            }
        }
    }
    return nullptr;
}

void
PartitionCoreModule::setBootLoaderInstallPath( const QString& path )
{
    cDebug() << "PCM::setBootLoaderInstallPath" << path;
    m_bootLoaderInstallPath = path;
}

static void
applyDefaultLabel( Partition* p, bool ( *predicate )( const Partition* ), const QString& label )
{
    if ( p->label().isEmpty() && predicate( p ) )
    {
        p->setLabel( label );
    }
}

void
PartitionCoreModule::layoutApply( Device* dev,
                                  qint64 firstSector,
                                  qint64 lastSector,
                                  Config::LuksGeneration luksFsType,
                                  QString luksPassphrase,
                                  PartitionNode* parent,
                                  const PartitionRole& role )
{
    const bool isEfi = PartUtils::isEfiSystem();
    QList< Partition* > partList
        = m_partLayout.createPartitions( dev, firstSector, lastSector, luksFsType, luksPassphrase, parent, role );

    // Partition::mountPoint() tells us where it is mounted **now**, while
    // PartitionInfo::mountPoint() says where it will be mounted in the target system.
    // .. the latter is more interesting.
    //
    // If we have a separate /boot, mark that one as bootable,
    // otherwise mark the root / as bootable.
    //
    // If the layout hasn't applied a label to the partition,
    //      apply a default label (to boot and root, at least).
    const auto is_boot = []( const Partition* p ) -> bool
    {
        const QString boot = QStringLiteral( "/boot" );
        return PartitionInfo::mountPoint( p ) == boot || p->mountPoint() == boot;
    };
    const auto is_root = []( const Partition* p ) -> bool
    {
        const QString root = QStringLiteral( "/" );
        return PartitionInfo::mountPoint( p ) == root || p->mountPoint() == root;
    };

    const bool separate_boot_partition
        = std::find_if( partList.constBegin(), partList.constEnd(), is_boot ) != partList.constEnd();
    for ( Partition* part : partList )
    {
        applyDefaultLabel( part, is_root, QStringLiteral( "root" ) );
        applyDefaultLabel( part, is_boot, QStringLiteral( "boot" ) );
        if ( ( separate_boot_partition && is_boot( part ) ) || ( !separate_boot_partition && is_root( part ) ) )
        {
            createPartition(
                dev, part, part->activeFlags() | ( isEfi ? KPM_PARTITION_FLAG( None ) : KPM_PARTITION_FLAG( Boot ) ) );
        }
        else
        {
            createPartition( dev, part );
        }
    }
}

void
PartitionCoreModule::layoutApply( Device* dev,
                                  qint64 firstSector,
                                  qint64 lastSector,
                                  Config::LuksGeneration luksFsType,
                                  QString luksPassphrase )
{
    layoutApply( dev,
                 firstSector,
                 lastSector,
                 luksFsType,
                 luksPassphrase,
                 dev->partitionTable(),
                 PartitionRole( PartitionRole::Primary ) );
}

void
PartitionCoreModule::revert()
{
    if ( auto* queue = Calamares::JobQueue::instance(); queue && queue->isRunning() )
    { cWarning() << "Refusing to discard models while jobs are running."; return; }
    QMutexLocker locker( &m_revertMutex );
    qDeleteAll( m_deviceInfos );
    m_deviceInfos.clear();
    doInit();
    updateIsDirty();
    Q_EMIT reverted();
}


void
PartitionCoreModule::revertAllDevices()
{
    if ( auto* queue = Calamares::JobQueue::instance(); queue && queue->isRunning() )
    { cWarning() << "Refusing to discard models while jobs are running."; return; }
    for ( auto it = m_deviceInfos.begin(); it != m_deviceInfos.end(); )
    {
        // In new VGs device info, there will be always a CreateVolumeGroupJob as the first job in jobs list
        if ( dynamic_cast< LvmDevice* >( ( *it )->device.data() ) )
        {
            ( *it )->isAvailable = true;

            if ( !( *it )->jobs().empty() )
            {
                CreateVolumeGroupJob* vgJob = dynamic_cast< CreateVolumeGroupJob* >( ( *it )->jobs().first().data() );

                if ( vgJob )
                {
                    vgJob->undoPreview();

                    ( *it )->forgetChanges();

                    m_deviceModel->removeDevice( ( *it )->device.data() );

                    it = m_deviceInfos.erase( it );

                    continue;
                }
            }
        }

        revertDevice( ( *it )->device.data(), false );
        ++it;
    }

    refreshAfterModelChange();
}


void
PartitionCoreModule::revertDevice( Device* dev, bool individualRevert )
{
    if ( auto* queue = Calamares::JobQueue::instance(); queue && queue->isRunning() )
    { cWarning() << "Refusing to replace a device model while jobs are running."; return; }
    QMutexLocker locker( &m_revertMutex );
    DeviceInfo* devInfo = infoForDevice( dev );

    if ( !devInfo )
    {
        return;
    }
    devInfo->forgetChanges();
    CoreBackend* backend = CoreBackendManager::self()->backend();
    Device* newDev = backend->scanDevice( devInfo->device->deviceNode() );
    if ( !newDev )
    {
        cWarning() << "Device disappeared during rescan";
        return;
    }
    PartitionStorage::rememberDevice( newDev );
    devInfo->device.reset( newDev );
    devInfo->partitionModel->init( newDev, m_osproberLines );

    m_deviceModel->swapDevice( dev, newDev );

    QList< Device* > devices;
    for ( DeviceInfo* const info : m_deviceInfos )
    {
        if ( info && !info->device.isNull() && info->device->type() == Device::Type::Disk_Device )
        {
            devices.append( info->device.data() );
        }
    }

    m_bootLoaderModel->init( devices );

    if ( individualRevert )
    {
        refreshAfterModelChange();
    }
    Q_EMIT deviceReverted( newDev );
}


void
PartitionCoreModule::asyncRevertDevice( Device* dev, std::function< void() > callback )
{
    QFutureWatcher< void >* watcher = new QFutureWatcher< void >();
    connect( watcher,
             &QFutureWatcher< void >::finished,
             this,
             [ watcher, callback ]
             {
                 callback();
                 watcher->deleteLater();
             } );

#if QT_VERSION < QT_VERSION_CHECK( 6, 0, 0 )
    QFuture< void > future = QtConcurrent::run( this, &PartitionCoreModule::revertDevice, dev, true );
#else
    QFuture< void > future = QtConcurrent::run( &PartitionCoreModule::revertDevice, this, dev, true );
#endif
    watcher->setFuture( future );
}


void
PartitionCoreModule::clearJobs()
{
    foreach ( DeviceInfo* deviceInfo, m_deviceInfos )
    {
        deviceInfo->forgetChanges();
    }
    updateIsDirty();
}

void
PartitionCoreModule::clearJobs( Device* device, Partition* partition )
{
    DeviceInfo* devInfo = infoForDevice( device );

    if ( devInfo )
    {
        devInfo->takeJobs( partition );
    }
}


bool
PartitionCoreModule::isDirty()
{
    return m_isDirty;
}

bool
PartitionCoreModule::isVGdeactivated( LvmDevice* device )
{
    for ( DeviceInfo* deviceInfo : m_deviceInfos )
    {
        if ( device == deviceInfo->device.data() && !deviceInfo->isAvailable )
        {
            return true;
        }
    }

    return false;
}

QList< PartitionCoreModule::SummaryInfo >
PartitionCoreModule::createSummaryInfo() const
{
    QList< SummaryInfo > lst;
    for ( auto deviceInfo : m_deviceInfos )
    {
        if ( !deviceInfo->isDirty() )
        {
            continue;
        }
        SummaryInfo summaryInfo;
        summaryInfo.deviceName = deviceInfo->device->name();
        summaryInfo.deviceNode = deviceInfo->device->deviceNode();

        Device* deviceBefore = deviceInfo->immutableDevice.data();
        summaryInfo.partitionModelBefore = new PartitionModel;
        summaryInfo.partitionModelBefore->init( deviceBefore, m_osproberLines );
        // Make deviceBefore a child of partitionModelBefore so that it is not
        // leaked (as long as partitionModelBefore is deleted)
        deviceBefore->setParent( summaryInfo.partitionModelBefore );

        summaryInfo.partitionModelAfter = new PartitionModel;
        summaryInfo.partitionModelAfter->init( deviceInfo->device.data(), m_osproberLines );

        lst << summaryInfo;
    }
    return lst;
}
