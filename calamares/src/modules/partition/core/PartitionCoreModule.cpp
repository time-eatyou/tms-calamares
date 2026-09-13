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
PartitionCoreModule::init()
{
    QMutexLocker locker( &m_revertMutex );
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
    m_osproberLines = PartUtils::runOsprober( this->deviceModel() );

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
    if ( device->type() == Device::Type::SoftwareRAID_Device || device->type() == Device::Type::FakeRAID_Device
         || SoftwareRAID::isRaidMember( device->deviceNode() ) || SoftwareRAID::isRaidPath( device->deviceNode() ) || knownRaidMember )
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
    for ( const auto& name : QDir( sys + "/slaves" ).entryList( QDir::Dirs | QDir::NoDotAndDotDot ) )
    {
        const QString member = "/dev/" + name;
        members.insert( member, PartitionStorage::stableIdentityForNode( member ) );
        const QString parent = QFileInfo( QFileInfo( "/sys/class/block/" + name ).canonicalFilePath() ).dir().dirName();
        const QString disk = "/dev/" + parent;
        const QString identity = PartitionStorage::stableIdentityForNode( disk );
        if ( disks.contains( disk ) || identity.isEmpty() || disks.values().contains( identity )
             || !PartitionStorage::validatePlannedDevice( disk, &error ) )
        { if ( error.isEmpty() ) { error = "RAID1 boot disks must have distinct verified identities."; } return {}; }
        disks.insert( disk, identity );
        const auto table = PartitionStorage::scannedTable( disk );
        diskTables.insert( disk, table.toVariantMap() );
        if ( !PartUtils::isEfiSystem() )
        {
            bool bootable = false;
            const auto partitions = table.value( "partitions" ).toArray();
            if ( table.value( "label" ).toString() == "gpt" )
            {
                for ( const auto& entry : partitions )
                {
                    const auto partition = entry.toObject();
                    if ( partition.value( "type" ).toString().compare( "21686148-6449-6e6f-744e-656564454649", Qt::CaseInsensitive ) == 0
                         && partition.value( "node" ).toString() != member
                         && partition.value( "size" ).toVariant().toLongLong()
                              * table.value( "sectorsize" ).toInt( 512 ) >= 8 * 1024 * 1024 )
                    { bootable = true; }
                }
            }
            else if ( table.value( "label" ).toString() == "dos" && !partitions.isEmpty() )
            {
                bootable = true;
                for ( const auto& entry : partitions )
                {
                    if ( entry.toObject().value( "start" ).toVariant().toLongLong()
                         * table.value( "sectorsize" ).toInt( 512 ) < 1024 * 1024 ) { bootable = false; }
                }
            }
            if ( !bootable ) { error = "Missing independent BIOS embedding space on " + disk; return {}; }
            biosTargets.append( disk );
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

Calamares::JobList
PartitionCoreModule::jobs( const Config* config ) const
{
    Calamares::JobList lst;
    QList< Device* > devices;
    QString planError;
    const QVariantMap raidPlan = makeRaidInstallPlan( this, planError );
    auto* storage = Calamares::JobQueue::instance()->globalStorage();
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
    return m_hasRootMountPoint;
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
