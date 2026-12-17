/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-FileCopyrightText: 2014-2017 Teo Mrnjavac <teo@kde.org>
 *   SPDX-FileCopyrightText: 2017-2019 Adriaan de Groot <groot@kde.org>
 *   SPDX-FileCopyrightText: 2019 Collabora Ltd
 *   SPDX-FileCopyrightText: 2021 Anubhav Choudhary <ac.10edu@gmail.com>
 *   SPDX-FileCopyrightText: 2023 Evan James <dalto@fastmail.com>
 *   SPDX-License-Identifier: GPL-3.0-or-later
 *
 *   Calamares is Free Software: see the License-Identifier above.
 *
 */

#include "ChoicePage.h"

#include "Config.h"

#include "core/BootLoaderModel.h"
#include "core/DeviceModel.h"
#include "core/DeviceIdentity.h"
#include "core/KPMHelpers.h"
#include "core/OsproberEntry.h"
#include "core/PartUtils.h"
#include "core/PartitionActions.h"
#include "core/PartitionCoreModule.h"
#include "core/PartitionInfo.h"
#include "core/PartitionModel.h"
#include "core/RaidProbe.h"
#include "gui/BootInfoWidget.h"
#include "gui/DeviceInfoWidget.h"
#include "gui/PartitionBarsView.h"
#include "gui/PartitionLabelsView.h"
#include "gui/PartitionSplitterWidget.h"
#include "gui/ScanningDialog.h"

#include "Branding.h"
#include "GlobalStorage.h"
#include "JobQueue.h"
#include "compat/CheckBox.h"
#include "partition/PartitionIterator.h"
#include "partition/PartitionQuery.h"
#include "utils/Gui.h"
#include "utils/Logger.h"
#include "utils/Retranslator.h"
#include "utils/String.h"
#include "utils/Units.h"
#include "widgets/PrettyRadioButton.h"

#include <kpmcore/core/device.h>
#include <kpmcore/core/softwareraid.h>
#include <kpmcore/fs/lvm2_pv.h>

#include <QBoxLayout>
#include <QButtonGroup>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QLabel>
#include <QListWidget>
#include <QListView>
#include <QMessageBox>
#include <QPushButton>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrent>

using Calamares::Partition::findPartitionByPath;
using Calamares::Partition::isPartitionFreeSpace;
using Calamares::Partition::PartitionIterator;
using Calamares::Widgets::PrettyRadioButton;
using InstallChoice = Config::InstallChoice;
using SwapChoice = Config::SwapChoice;

/**
 * @brief ChoicePage::ChoicePage is the default constructor. Called on startup as part of
 *      the module loading code path.
 * @param parent the QWidget parent.
 */
ChoicePage::ChoicePage( Config* config, QWidget* parent )
    : QWidget( parent )
    , m_config( config )
    , m_nextEnabled( false )
    , m_core( nullptr )
    , m_isEfi( false )
    , m_grp( nullptr )
    , m_alongsideButton( nullptr )
    , m_eraseButton( nullptr )
    , m_replaceButton( nullptr )
    , m_somethingElseButton( nullptr )
    , m_eraseSwapChoiceComboBox( nullptr )
    , m_deviceInfoWidget( nullptr )
    , m_beforePartitionBarsView( nullptr )
    , m_beforePartitionLabelsView( nullptr )
    , m_bootloaderComboBox( nullptr )
    , m_enableEncryptionWidget( true )
{
    setupUi( this );

    auto gs = Calamares::JobQueue::instance()->globalStorage();

    m_enableEncryptionWidget = gs->value( "enableLuksAutomatedPartitioning" ).toBool();

    // Set up drives combo
    m_mainLayout->setDirection( QBoxLayout::TopToBottom );
    m_drivesLayout->setDirection( QBoxLayout::LeftToRight );

    BootInfoWidget* bootInfoWidget = new BootInfoWidget( this );
    m_drivesLayout->insertWidget( 0, bootInfoWidget );
    m_drivesLayout->insertSpacing( 1, Calamares::defaultFontHeight() / 2 );

    m_drivesCombo = new QComboBox( this );
    m_mainLayout->setStretchFactor( m_drivesLayout, 0 );
    m_mainLayout->setStretchFactor( m_rightLayout, 1 );
    m_drivesLabel->setBuddy( m_drivesCombo );

    m_drivesLayout->insertWidget( 3, m_drivesCombo );

    m_createRaid1Button = new QPushButton( this );
    m_drivesLayout->insertWidget( 4, m_createRaid1Button );

    m_deviceInfoWidget = new DeviceInfoWidget;
    m_drivesLayout->insertWidget( 5, m_deviceInfoWidget );

    for ( const auto tool : { Config::PartitionTool::Sfdisk, Config::PartitionTool::Parted } )
    {
        m_partitionToolCombo->addItem( QString(), QVariant::fromValue( tool ) );
    }
    m_partitionToolLabel->setVisible( m_config->showPartitionToolSelector() );
    m_partitionToolCombo->setVisible( m_config->showPartitionToolSelector() );
    m_partitionToolCombo->setCurrentIndex( m_partitionToolCombo->findData( QVariant::fromValue( m_config->partitionTool() ) ) );
    connect( m_partitionToolCombo, &QComboBox::currentIndexChanged, this, [ this ]( int index )
    {
        if ( index >= 0 )
        {
            m_config->setPartitionTool( m_partitionToolCombo->itemData( index ).value< Config::PartitionTool >() );
        }
    } );

    m_messageLabel->setWordWrap( true );
    m_messageLabel->hide();

    Calamares::unmarginLayout( m_itemsLayout );

    // Drive selector + preview
    CALAMARES_RETRANSLATE_SLOT( &ChoicePage::retranslate );

    m_previewBeforeFrame->setSizePolicy( QSizePolicy::Preferred, QSizePolicy::Expanding );
    m_previewAfterFrame->setSizePolicy( QSizePolicy::Preferred, QSizePolicy::Expanding );
    m_previewAfterLabel->hide();
    m_previewAfterFrame->hide();
    m_encryptWidget->hide();
    m_reuseHomeCheckBox->hide();
    gs->insert( "reuseHome", false );

    const bool showHybridBootloaderOption = gs->value( "showHybridBootloaderOption" ).toBool();
    m_hybridBootloaderCheckBox->setVisible( showHybridBootloaderOption );
    m_hybridBootloaderCheckBox->setChecked( gs->value( "createHybridBootloaderLayout" ).toBool() );
    if ( showHybridBootloaderOption )
    {
        gs->insert( "installHybridGRUB", m_hybridBootloaderCheckBox->isChecked() );
    }

    updateNextEnabled();
}

ChoicePage::~ChoicePage() {}

void
ChoicePage::retranslate()
{
    retranslateUi( this );
    for ( int index = 0; index < m_partitionToolCombo->count(); ++index )
    {
        m_partitionToolCombo->setItemText(
            index, Config::partitionToolDisplayName( m_partitionToolCombo->itemData( index ).value< Config::PartitionTool >() ) );
    }
    m_partitionToolCombo->setToolTip( Config::partitionToolTooltip() );
    m_partitionToolLabel->setToolTip( Config::partitionToolTooltip() );
    m_drivesLabel->setText( tr( "Select storage de&vice:", "@label" ) );
    m_createRaid1Button->setText( tr( "Select two disks for RAID1", "@action" ) );
    m_previewBeforeLabel->setText( tr( "Current:", "@label" ) );
    m_previewAfterLabel->setText( tr( "After:", "@label" ) );
    m_hybridBootloaderCheckBox->setText( tr( "Install for both UEFI and legacy BIOS boot", "@option:check" ) );
    m_hybridBootloaderCheckBox->setToolTip(
        tr( "Automatic erase partitioning will create both required boot partitions. "
            "With manual partitioning, you must provide an EFI system partition and, on GPT disks, a BIOS boot partition.",
            "@info:tooltip" ) );

    updateSwapChoicesTr();
    updateChoiceButtonsTr();
    updateActionDescriptionsTr();
}

/** @brief Sets the @p model for the given @p box and adjusts UI sizes to match.
 *
 * The model provides data for drawing the items in the model; the
 * drawing itself is done by the delegate, which may end up drawing a
 * different width in the popup than in the collapsed combo box.
 *
 * Make the box wide enough to accomodate the whole expanded delegate;
 * this avoids cases where the popup would truncate data being drawn
 * because the overall box is sized too narrow.
 */
void
setModelToComboBox( QComboBox* box, QAbstractItemModel* model )
{
    box->setModel( model );
    if ( model->rowCount() > 0 )
    {
        QStyleOptionViewItem options;
        options.initFrom( box );
        auto delegateSize = box->itemDelegate()->sizeHint( options, model->index( 0, 0 ) );
        box->setMinimumWidth( delegateSize.width() );
    }
}

void
ChoicePage::init( PartitionCoreModule* core )
{
    m_core = core;
    m_isEfi = PartUtils::isEfiSystem();

    setupChoices();
    connect( m_config, &Config::partitionToolChanged, this, &ChoicePage::syncPartitionTool );
    syncPartitionTool();

    // We need to do this because a PCM revert invalidates the deviceModel.
    connect( core,
             &PartitionCoreModule::reverted,
             this,
             [ = ]
             {
                 setModelToComboBox( m_drivesCombo, core->deviceModel() );
                 restoreSelectedDevice();
             } );
    setModelToComboBox( m_drivesCombo, core->deviceModel() );

    connect( m_drivesCombo, qOverload< int >( &QComboBox::currentIndexChanged ), this, &ChoicePage::applyDeviceChoice );
    connect( m_drivesCombo, qOverload< int >( &QComboBox::activated ), this, &ChoicePage::onDriveActivated );
    connect( m_createRaid1Button, &QPushButton::clicked, this, &ChoicePage::onCreateRaid1Clicked );
    connect( m_encryptWidget, &EncryptWidget::stateChanged, this, &ChoicePage::onEncryptWidgetStateChanged );
    connect(
        m_reuseHomeCheckBox, Calamares::checkBoxStateChangedSignal, this, &ChoicePage::onHomeCheckBoxStateChanged );
    connect( m_hybridBootloaderCheckBox,
             Calamares::checkBoxStateChangedSignal,
             this,
             &ChoicePage::onHybridBootloaderStateChanged );

    ChoicePage::applyDeviceChoice();
}

/** @brief Creates a combobox with the given choices in it.
 *
 * Pre-selects the choice given by @p dflt.
 * No texts are set -- that happens later by the translator functions.
 */
static inline QComboBox*
createCombo( const QSet< SwapChoice >& s, SwapChoice dflt )
{
    QComboBox* box = new QComboBox;
    for ( SwapChoice c : { SwapChoice::NoSwap,
                           SwapChoice::SmallSwap,
                           SwapChoice::FullSwap,
                           SwapChoice::ReuseSwap,
                           SwapChoice::SwapFile } )
    {
        if ( s.contains( c ) )
        {
            box->addItem( QString(), c );
        }
    }

    int dfltIndex = box->findData( dflt );
    if ( dfltIndex >= 0 )
    {
        box->setCurrentIndex( dfltIndex );
    }

    return box;
}

/**
 * @brief ChoicePage::setupChoices creates PrettyRadioButton objects for the action
 *      choices.
 * @warning This must only run ONCE because it creates signal-slot connections for the
 *      actions. When an action is triggered, it runs action-specific code that may
 *      change the internal state of the PCM, and it updates the bottom preview (or
 *      split) widget.
 *      Synchronous loading ends here.
 */
void
ChoicePage::setupChoices()
{
    // sample os-prober output:
    // /dev/sda2:Windows 7 (loader):Windows:chain
    // /dev/sda6::Arch:linux
    //
    // There are three possibilities we have to consider:
    //  - There are no operating systems present
    //  - There is one operating system present
    //  - There are multiple operating systems present
    //
    // There are three outcomes we have to provide:
    //  1) Wipe+autopartition
    //  2) Resize+autopartition
    //  3) Manual
    //  TBD: upgrade option?

    QSize iconSize( Calamares::defaultIconSize().width() * 2, Calamares::defaultIconSize().height() * 2 );
    m_grp = new QButtonGroup( this );

    m_alongsideButton = new PrettyRadioButton;
    m_alongsideButton->setIconSize( iconSize );
    m_alongsideButton->setIcon(
        Calamares::defaultPixmap( Calamares::PartitionAlongside, Calamares::Original, iconSize ) );
    m_alongsideButton->addToGroup( m_grp, InstallChoice::Alongside );

    m_eraseButton = new PrettyRadioButton;
    m_eraseButton->setIconSize( iconSize );
    m_eraseButton->setIcon( Calamares::defaultPixmap( Calamares::PartitionEraseAuto, Calamares::Original, iconSize ) );
    m_eraseButton->addToGroup( m_grp, InstallChoice::Erase );

    m_replaceButton = new PrettyRadioButton;

    m_replaceButton->setIconSize( iconSize );
    m_replaceButton->setIcon(
        Calamares::defaultPixmap( Calamares::PartitionReplaceOs, Calamares::Original, iconSize ) );
    m_replaceButton->addToGroup( m_grp, InstallChoice::Replace );

    // Fill up swap options
    if ( m_config->swapChoices().count() > 1 )
    {
        m_eraseSwapChoiceComboBox = createCombo( m_config->swapChoices(), m_config->swapChoice() );
        m_eraseButton->addOptionsComboBox( m_eraseSwapChoiceComboBox );
    }

    if ( m_config->eraseFsTypes().count() > 1 )
    {
        m_eraseFsTypesChoiceComboBox = new QComboBox;
        m_eraseFsTypesChoiceComboBox->addItems( m_config->eraseFsTypes() );
        connect(
            m_eraseFsTypesChoiceComboBox, &QComboBox::currentTextChanged, m_config, &Config::setEraseFsTypeChoice );
        connect( m_config, &Config::eraseModeFilesystemChanged, this, &ChoicePage::onActionChanged );
        m_eraseButton->addOptionsComboBox( m_eraseFsTypesChoiceComboBox );

        // Also offer it for "replace
        m_replaceFsTypesChoiceComboBox = new QComboBox;
        m_replaceFsTypesChoiceComboBox->addItems( m_config->eraseFsTypes() );
        connect( m_replaceFsTypesChoiceComboBox,
                 &QComboBox::currentTextChanged,
                 m_config,
                 &Config::setReplaceFilesystemChoice );
        connect( m_config, &Config::replaceModeFilesystemChanged, this, &ChoicePage::onActionChanged );
        m_replaceButton->addOptionsComboBox( m_replaceFsTypesChoiceComboBox );
    }

    m_itemsLayout->addWidget( m_alongsideButton );
    m_itemsLayout->addWidget( m_replaceButton );
    m_itemsLayout->addWidget( m_eraseButton );

    m_somethingElseButton = new PrettyRadioButton;
    m_somethingElseButton->setIconSize( iconSize );
    m_somethingElseButton->setIcon(
        Calamares::defaultPixmap( Calamares::PartitionManual, Calamares::Original, iconSize ) );
    m_itemsLayout->addWidget( m_somethingElseButton );
    m_somethingElseButton->addToGroup( m_grp, InstallChoice::Manual );

    m_itemsLayout->addStretch();

    connect( m_grp,
             &QButtonGroup::idToggled,
             this,
             [ this ]( int id, bool checked )
             {
                 if ( checked )  // An action was picked.
                 {
                     m_config->setInstallChoice( id );
                     updateNextEnabled();

                     Q_EMIT actionChosen();
                 }
                 else  // An action was unpicked, either on its own or because of another selection.
                 {
                     if ( m_grp->checkedButton() == nullptr )  // If no other action is chosen, we must
                     {
                         // set m_choice to NoChoice and reset previews.
                         m_config->setInstallChoice( InstallChoice::NoChoice );
                         updateNextEnabled();

                         Q_EMIT actionChosen();
                     }
                 }
             } );

    m_rightLayout->setStretchFactor( m_itemsLayout, 1 );
    m_rightLayout->setStretchFactor( m_previewBeforeFrame, 0 );
    m_rightLayout->setStretchFactor( m_previewAfterFrame, 0 );

    connect( this, &ChoicePage::actionChosen, this, &ChoicePage::onActionChanged );
    if ( m_eraseSwapChoiceComboBox )
    {
        connect( m_eraseSwapChoiceComboBox,
                 QOverload< int >::of( &QComboBox::currentIndexChanged ),
                 this,
                 &ChoicePage::onEraseSwapChoiceChanged );
    }

    updateSwapChoicesTr();
    updateChoiceButtonsTr();
}

/**
 * @brief ChoicePage::selectedDevice queries the device picker (which may be a combo or
 *      a list view) to get a pointer to the currently selected Device.
 * @return a Device pointer, valid in the current state of the PCM, or nullptr if
 *      something goes wrong.
 */
Device*
ChoicePage::selectedDevice()
{
    if ( !m_drivesCombo || m_drivesCombo->currentIndex() < 0 )
    {
        return nullptr;
    }
    Device* const currentDevice = m_core->deviceModel()->deviceForIndex(
        m_core->deviceModel()->index( m_drivesCombo->currentIndex(), 0 ) );
    return currentDevice;
}

void
ChoicePage::restoreSelectedDevice()
{
    if ( !m_drivesCombo || !m_core || !m_core->deviceModel() )
    {
        return;
    }

    QModelIndex selected = m_core->deviceModel()->indexForStableIdentity( m_lastSelectedDeviceIdentity );
    if ( selected.isValid() )
    {
        m_drivesCombo->setCurrentIndex( selected.row() );
        return;
    }
    if ( !m_lastSelectedDeviceIdentity.isEmpty() )
    {
        cWarning() << "Previously selected device identity disappeared or changed during a rescan:"
                   << m_lastSelectedDeviceIdentity;
        m_drivesCombo->setCurrentIndex( -1 );
        return;
    }
    if ( !m_lastSelectedDevicePath.isEmpty() )
    {
        m_drivesCombo->setCurrentIndex( -1 );
        return;
    }
    if ( !selected.isValid() && m_core->deviceModel()->rowCount() > 0 )
    {
        selected = m_core->deviceModel()->index( 0, 0 );
    }
    if ( selected.isValid() )
    {
        m_drivesCombo->setCurrentIndex( selected.row() );
    }
}

void
ChoicePage::hideButtons()
{
    m_eraseButton->hide();
    m_replaceButton->hide();
    m_alongsideButton->hide();
    m_somethingElseButton->hide();
}

void
ChoicePage::checkInstallChoiceRadioButton( InstallChoice c )
{
    QSignalBlocker b( m_grp );
    m_grp->setExclusive( false );
    // If c == InstallChoice::NoChoice none will match and all are deselected
    m_eraseButton->setChecked( InstallChoice::Erase == c );
    m_replaceButton->setChecked( InstallChoice::Replace == c );
    m_alongsideButton->setChecked( InstallChoice::Alongside == c );
    m_somethingElseButton->setChecked( InstallChoice::Manual == c );
    m_grp->setExclusive( true );
}

/**
 * @brief ChoicePage::applyDeviceChoice handler for the selected event of the device
 *      picker. Calls ChoicePage::selectedDevice() to get the current Device*, then
 *      updates the preview widget for the on-disk state (calls ChoicePage::
 *      updateDeviceStatePreview()) and finally sets up the available actions and their
 *      text by calling ChoicePage::setupActions().
 */
void
ChoicePage::applyDeviceChoice()
{
    if ( !selectedDevice() )
    {
        hideButtons();
        return;
    }

    if ( m_core->isDirty() )
    {
        ScanningDialog::run(
            QtConcurrent::run(
                [ = ]
                {
                    QMutexLocker locker( &m_coreMutex );
                    m_core->revertAllDevices();
                } ),
            [ this ] { continueApplyDeviceChoice(); },
            this );
    }
    else
    {
        continueApplyDeviceChoice();
    }
}

void
ChoicePage::continueApplyDeviceChoice()
{
    Device* currd = selectedDevice();

    // The device should only be nullptr immediately after a PCM reset.
    // applyDeviceChoice() will be called again momentarily as soon as we handle the
    // PartitionCoreModule::reverted signal.
    if ( !currd )
    {
        hideButtons();
        return;
    }

    updateDeviceStatePreview();

    // Preview setup done. Now we show/hide choices as needed.
    setupActions();

    const QString currentDevicePath = currd->deviceNode();
    syncBootLoaderWithSelectedDevice();
    cDebug() << "Previous device" << m_lastSelectedDevicePath << "new device" << currentDevicePath;
    const QString currentDeviceIdentity = PartitionStorage::stableIdentity( currd );
    if ( m_lastSelectedDeviceIdentity != currentDeviceIdentity || m_lastSelectedDevicePath != currentDevicePath )
    {
        m_previousSelectedDeviceIdentity = m_lastSelectedDeviceIdentity;
        m_lastSelectedDeviceIndex = m_drivesCombo->currentIndex();
        m_lastSelectedDevicePath = currentDevicePath;
        m_lastSelectedDeviceIdentity = currentDeviceIdentity;
        const bool isRaid = SoftwareRAID::isRaidPath( currentDevicePath );
        // RAID installation must be an explicit choice. Never inherit the
        // distribution's ordinary-disk default erase action.
        m_config->setSwapChoice( isRaid ? Config::SwapChoice::NoSwap : m_config->initialSwapChoice() );
        const auto initialChoice = m_config->initialInstallChoice();
        const bool alongsideBlocked = initialChoice == InstallChoice::Alongside
            && m_config->partitionTool() == Config::PartitionTool::Parted;
        m_config->setInstallChoice(
            ( m_storageTransition || isRaid || alongsideBlocked ) ? InstallChoice::NoChoice : initialChoice );
        checkInstallChoiceRadioButton( m_config->installChoice() );
    }

    Q_EMIT actionChosen();
    Q_EMIT deviceChosen();
}

namespace
{
QString
raidMemberDisk( const QString& member )
{
    const QString sys = QStringLiteral( "/sys/class/block/" ) + QFileInfo( member ).fileName();
    if ( !QFile::exists( sys + QStringLiteral( "/partition" ) ) )
    {
        return member;
    }
    const QString parent = QFileInfo( QFileInfo( sys ).canonicalFilePath() ).dir().dirName();
    return parent.isEmpty() ? QString() : QStringLiteral( "/dev/" ) + parent;
}

QVariantMap
raidForDisk( const QString& disk )
{
    auto* queue = Calamares::JobQueue::instance();
    if ( !queue || !queue->globalStorage() )
    {
        return {};
    }
    for ( const QVariant& entry : queue->globalStorage()->value( "storageRaidSnapshot" ).toList() )
    {
        const QVariantMap array = entry.toMap();
        for ( const QString& member : array.value( "members" ).toStringList() )
        {
            if ( raidMemberDisk( member ) == disk )
            {
                return array;
            }
        }
    }
    return {};
}
}

void
ChoicePage::selectDeviceAndApplyAutomaticPartitioning( const QString& devicePath )
{
    const QModelIndex refreshed = m_core->deviceModel()->indexForDeviceNode( devicePath );
    if ( !refreshed.isValid() )
    {
        QMessageBox::critical( this,
                               tr( "Storage device unavailable" ),
                               tr( "The prepared storage device did not appear after rescanning: %1" ).arg( devicePath ) );
        return;
    }
    m_drivesCombo->setCurrentIndex( refreshed.row() );
    if ( selectedDevice() )
    {
        m_lastSelectedDevicePath = selectedDevice()->deviceNode();
        m_lastSelectedDeviceIdentity = PartitionStorage::stableIdentity( selectedDevice() );
    }
    m_config->setSwapChoice( SoftwareRAID::isRaidPath( devicePath ) ? Config::SwapChoice::NoSwap
                                                                    : m_config->initialSwapChoice() );
    m_eraseButton->setChecked( true );
}

void
ChoicePage::onDriveActivated( int index )
{
    Q_UNUSED( index )
    if ( m_storageTransition )
    {
        return;
    }
    Device* device = selectedDevice();
    if ( !device || device->type() != Device::Type::Disk_Device )
    {
        return;
    }
    const QString disk = device->deviceNode();
    const QVariantMap array = raidForDisk( disk );
    if ( array.isEmpty() )
    {
        auto* storage = Calamares::JobQueue::instance()->globalStorage();
        storage->remove( "storageDeferredRaidDismantle" );
        storage->remove( "storageDeferredRaidDismantleDisk" );
        storage->remove( "storageDeferredRaidDismantledDisk" );
        storage->remove( "storageDeferredRaid1Create" );
        return;
    }
    auto* storage = Calamares::JobQueue::instance()->globalStorage();
    QString imsmReason;
    const QVariantMap imsmPlan = PartitionRaid::singleDiskImsmReleasePlan(
        storage->value( "storageRaidSnapshot" ).toList(), disk, &imsmReason );
    const QString warningText = !imsmPlan.isEmpty()
        ? tr( "%1 is the sole visible member of a degraded IMSM RAID1. If confirmed, no disk operation will run yet. "
              "When installation starts, the installer will release mounts and LVM on %2, stop the volume and IMSM "
              "container in order, recheck %1, clear IMSM metadata only from %1, and partition it automatically. Continue?" )
              .arg( disk, imsmPlan.value( "releaseNode" ).toString() )
        : tr( "%1 is a member disk of %2 %3. If confirmed, no disk operation will run yet. When installation starts, "
              "the installer will stop the array, clear RAID metadata from all members, and automatically partition %1 "
              "as a single installation disk. Continue?" )
              .arg( disk,
                    array.value( "level" ).toString().isEmpty()
                        ? QStringLiteral( "RAID" )
                        : array.value( "level" ).toString().toUpper(),
                    array.value( "devicePath" ).toString() );
    const auto answer = QMessageBox::warning(
        this,
        tr( "RAID member disk" ),
        warningText,
        QMessageBox::Yes | QMessageBox::Cancel,
        QMessageBox::Cancel );
    if ( answer != QMessageBox::Yes )
    {
        const QModelIndex previous = m_core->deviceModel()->indexForStableIdentity( m_previousSelectedDeviceIdentity );
        if ( previous.isValid() )
        {
            m_drivesCombo->setCurrentIndex( previous.row() );
        }
        return;
    }

    m_storageTransition = true;
    if ( m_core->isDirty() )
    {
        // Keep the PartitionModel instances owned by the preview views alive.
        // A full revert() deletes every DeviceInfo (and its PartitionModel)
        // before the views have been rebound, so the signals emitted below can
        // dereference a stale selection model. Reverting devices in place
        // discards the preview while preserving the models' lifetime.
        m_core->revertAllDevices();
    }
    QString oldArray;
    QString error;
    if ( !m_core->dismantleRaidForDisk( disk, &oldArray, &error, true ) )
    {
        m_storageTransition = false;
        QMessageBox::critical( this, tr( "RAID selection could not be prepared" ), error );
        return;
    }
    Calamares::JobQueue::instance()->globalStorage()->remove( "storageDeferredRaid1Create" );
    selectDeviceAndApplyAutomaticPartitioning( disk );
    m_storageTransition = false;
}

void
ChoicePage::onCreateRaid1Clicked()
{
    if ( m_storageTransition )
    {
        return;
    }

    QDialog dialog( this );
    dialog.setWindowTitle( tr( "Select two disks for RAID1" ) );
    auto* layout = new QVBoxLayout( &dialog );
    auto* explanation = new QLabel(
        tr( "Select exactly two physical disks. Both disks will be erased. The smaller disk determines RAID1 capacity." ),
        &dialog );
    explanation->setWordWrap( true );
    layout->addWidget( explanation );
    auto* list = new QListWidget( &dialog );
    list->setSelectionMode( QAbstractItemView::MultiSelection );
    for ( int row = 0; row < m_core->deviceModel()->rowCount(); ++row )
    {
        const QModelIndex index = m_core->deviceModel()->index( row, 0 );
        Device* device = m_core->deviceModel()->deviceForIndex( index );
        if ( !device || device->type() != Device::Type::Disk_Device )
        {
            continue;
        }
        auto* item = new QListWidgetItem( m_core->deviceModel()->data( index, Qt::DisplayRole ).toString(), list );
        item->setData( Qt::UserRole, device->deviceNode() );
        if ( selectedDevice() && selectedDevice()->deviceNode() == device->deviceNode() )
        {
            item->setSelected( true );
        }
    }
    layout->addWidget( list );
    auto* buttons = new QDialogButtonBox( QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog );
    connect( buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept );
    connect( buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject );
    layout->addWidget( buttons );
    if ( dialog.exec() != QDialog::Accepted )
    {
        return;
    }
    QStringList disks;
    for ( const QListWidgetItem* item : list->selectedItems() )
    {
        disks.append( item->data( Qt::UserRole ).toString() );
    }
    if ( disks.size() != 2 )
    {
        QMessageBox::information( this,
                                  tr( "Select one disk instead" ),
                                  tr( "RAID1 requires exactly two disks. Otherwise, only one installation disk may be selected." ) );
        return;
    }
    const auto answer = QMessageBox::warning(
        this,
        tr( "Create RAID1" ),
        tr( "Combine %1 and %2 as RAID1? No disk operation will run yet. When installation starts, both selected "
            "disks will be erased, any RAID1 arrays they belong to will be dismantled, and a new RAID1 will be created." )
            .arg( disks.at( 0 ), disks.at( 1 ) ),
        QMessageBox::Yes | QMessageBox::No,
        QMessageBox::No );
    if ( answer != QMessageBox::Yes )
    {
        QMessageBox::information( this,
                                  tr( "RAID1 not selected" ),
                                  tr( "Without RAID1, only one installation disk may be selected." ) );
        return;
    }

    m_storageTransition = true;
    if ( m_core->isDirty() )
    {
        // See onDriveActivated(): the RAID choice is still only a plan, and
        // the existing view models must survive while the dirty preview is
        // discarded.
        m_core->revertAllDevices();
    }
    QString array;
    QString error;
    auto* storage = Calamares::JobQueue::instance()->globalStorage();
    storage->insert( "storageDeferredRaid1FilesystemChoice", m_config->eraseFsType() );
    if ( !m_core->createRaid1ForDisks( disks, &array, &error, true ) )
    {
        storage->remove( "storageDeferredRaid1FilesystemChoice" );
        m_storageTransition = false;
        QMessageBox::critical( this, tr( "RAID1 could not be prepared" ), error );
        return;
    }
    storage->remove( "storageDeferredRaid1FilesystemChoice" );
    m_encryptWidget->setEncryptionCheckbox( false );
    m_encryptWidget->hide();
    m_config->setSwapChoice( Config::SwapChoice::NoSwap );
    m_config->setInstallChoice( InstallChoice::Erase );
    checkInstallChoiceRadioButton( InstallChoice::Erase );
    m_messageLabel->setText(
        tr( "RAID1 creation is planned for %1 and %2. The disks will remain unchanged until installation starts.", "@info" )
            .arg( disks.at( 0 ), disks.at( 1 ) ) );
    m_messageLabel->show();
    updateNextEnabled();
    m_storageTransition = false;
}

void
ChoicePage::onActionChanged()
{
    if ( auto* storage = Calamares::JobQueue::instance()->globalStorage() )
    {
        QVariantMap raidPlan = storage->value( "storageDeferredRaid1Create" ).toMap();
        if ( !raidPlan.isEmpty() )
        {
            raidPlan.insert( "filesystem", m_config->eraseFsType() );
            storage->insert( "storageDeferredRaid1Create", raidPlan );
            m_config->setSwapChoice( Config::SwapChoice::NoSwap );
            updateNextEnabled();
            return;
        }
    }
    if ( m_enableEncryptionWidget )
    {
        if ( m_config->installChoice() == InstallChoice::Erase && m_eraseFsTypesChoiceComboBox )
        {
            m_encryptWidget->setFilesystem( FileSystem::typeForName( m_eraseFsTypesChoiceComboBox->currentText() ) );
        }
        else if ( m_config->installChoice() == InstallChoice::Replace && m_replaceFsTypesChoiceComboBox )
        {
            m_encryptWidget->setFilesystem( FileSystem::typeForName( m_replaceFsTypesChoiceComboBox->currentText() ) );
        }
    }

    Device* currd = selectedDevice();
    if ( currd )
    {
        applyActionChoice( m_config->installChoice() );
    }

    updateNextEnabled();
}

void
ChoicePage::onEraseSwapChoiceChanged()
{
    if ( m_eraseSwapChoiceComboBox )
    {
        m_config->setSwapChoice( m_eraseSwapChoiceComboBox->currentData().toInt() );
        onActionChanged();
    }
}

void
ChoicePage::applyActionChoice( InstallChoice choice )
{
    cDebug() << "InstallChoice" << choice << Config::installChoiceNames().find( choice );
    m_beforePartitionBarsView->selectionModel()->disconnect( SIGNAL( currentRowChanged( QModelIndex, QModelIndex ) ) );
    auto priorSelection = m_beforePartitionBarsView->selectionModel()->currentIndex();
    m_beforePartitionBarsView->selectionModel()->clearSelection();
    m_beforePartitionBarsView->selectionModel()->clearCurrentIndex();

    switch ( choice )
    {
    case InstallChoice::Erase:
    {
        syncBootLoaderWithSelectedDevice();
        auto gs = Calamares::JobQueue::instance()->globalStorage();
        // RAID planning validates the boot target immediately when the action
        // is selected. Synchronize the visible BIOS combo before building that
        // plan; onLeave() is too late for the live preview.
        if ( !m_isEfi && !m_bootloaderComboBox.isNull() )
        {
            const QVariant bootPath = m_bootloaderComboBox->currentData( BootLoaderModel::BootLoaderPathRole );
            if ( bootPath.isValid() )
            {
                m_core->setBootLoaderInstallPath( bootPath.toString() );
            }
        }
        PartitionActions::Choices::AutoPartitionOptions options { gs->value( "defaultPartitionTableType" ).toString(),
                                                                  m_config->eraseFsType(),
                                                                  m_config->luksFileSystemType(),
                                                                  m_encryptWidget->passphrase(),
                                                                  gs->value( "efiSystemPartition" ).toString(),
                                                                  Calamares::GiBtoBytes(
                                                                      gs->value( "requiredStorageGiB" ).toDouble() ),
                                                                  m_config->swapChoice() };

        Device* eraseDevice = selectedDevice();
        if ( !eraseDevice )
        {
            m_messageLabel->setText( tr( "Automatic partitioning was blocked: no storage device is selected.", "@info" ) );
            m_messageLabel->show();
            m_config->setInstallChoice( InstallChoice::NoChoice );
            updateNextEnabled();
            break;
        }
        const QString eraseDeviceIdentity = m_lastSelectedDeviceIdentity;
        const auto resolveEraseDevice = [ this, eraseDeviceIdentity ]
        {
            const QModelIndex index = m_core->deviceModel()->indexForStableIdentity( eraseDeviceIdentity );
            return index.isValid() ? m_core->deviceModel()->deviceForIndex( index ) : nullptr;
        };

        const auto applyErase = [ this, options, resolveEraseDevice ]
        {
            QString error;
            Device* target = resolveEraseDevice();
            if ( !target )
            {
                error = tr( "The selected storage device disappeared during rescan." );
            }
            if ( !target || !PartitionActions::doAutopartition( m_core, target, options, &error ) )
            {
                m_messageLabel->setText( tr( "Automatic partitioning was blocked: %1", "@info" )
                                             .arg( error.toHtmlEscaped() ) );
                m_messageLabel->show();
                m_config->setInstallChoice( InstallChoice::NoChoice );
                updateNextEnabled();
                return;
            }
            Q_EMIT deviceChosen();
        };

        if ( m_core->isDirty() )
        {
            ScanningDialog::run(
                QtConcurrent::run(
                [ this, resolveEraseDevice ]
                {
                    QMutexLocker locker( &m_coreMutex );
                    if ( Device* target = resolveEraseDevice() )
                    {
                        m_core->revertDevice( target );
                    }
                } ),
                [ applyErase ]
                {
                    applyErase();
                },
                this );
        }
        else
        {
            applyErase();
        }
    }
    break;
    case InstallChoice::Replace:
        if ( m_core->isDirty() )
        {
            ScanningDialog::run(
                QtConcurrent::run(
                    [ = ]
                    {
                        QMutexLocker locker( &m_coreMutex );
                        m_core->revertDevice( selectedDevice() );
                    } ),
                [] {},
                this );
        }
        connect( m_beforePartitionBarsView->selectionModel(),
                 &QItemSelectionModel::currentRowChanged,
                 this,
                 &ChoicePage::onPartitionToReplaceSelected,
                 Qt::UniqueConnection );

        // Maintain the selection for replace
        if ( priorSelection.isValid() )
        {
            m_beforePartitionBarsView->selectionModel()->setCurrentIndex( priorSelection, QItemSelectionModel::Select );
        }
        break;

    case InstallChoice::Alongside:
        if ( m_core->isDirty() )
        {
            ScanningDialog::run(
                QtConcurrent::run(
                    [ = ]
                    {
                        QMutexLocker locker( &m_coreMutex );
                        m_core->revertDevice( selectedDevice() );
                    } ),
                [ this ]
                {
                    // We need to reupdate after reverting because the splitter widget is
                    // not a true view.
                    updateActionChoicePreview( m_config->installChoice() );
                    updateNextEnabled();
                },
                this );
        }

        connect( m_beforePartitionBarsView->selectionModel(),
                 &QItemSelectionModel::currentRowChanged,
                 this,
                 &ChoicePage::doAlongsideSetupSplitter,
                 Qt::UniqueConnection );
        break;
    case InstallChoice::Manual:
        if ( m_core->isDirty() )
        {
            ScanningDialog::run(
                QtConcurrent::run(
                    [ = ]
                    {
                        QMutexLocker locker( &m_coreMutex );
                        m_core->revertDevice( selectedDevice() );
                    } ),
                [] {},
                this );
        }
        break;
    case InstallChoice::NoChoice:
        break;
    }
    updateNextEnabled();
    updateActionChoicePreview( choice );
}

void
ChoicePage::doAlongsideSetupSplitter( const QModelIndex& current, const QModelIndex& previous )
{
    Q_UNUSED( previous )
    if ( !current.isValid() )
    {
        return;
    }

    if ( !m_afterPartitionSplitterWidget )
    {
        return;
    }

    const PartitionModel* modl = qobject_cast< const PartitionModel* >( current.model() );
    if ( !modl )
    {
        return;
    }

    Partition* part = modl->partitionForIndex( current );
    if ( !part )
    {
        cDebug() << "Partition not found for index" << current;
        return;
    }

    double requiredStorageGB
        = Calamares::JobQueue::instance()->globalStorage()->value( "requiredStorageGiB" ).toDouble();

    qint64 requiredStorageB = Calamares::GiBtoBytes( requiredStorageGB + 0.1 + 2.0 );

    m_afterPartitionSplitterWidget->setSplitPartition( part->partitionPath(),
                                                       qRound64( part->used() * 1.1 ),
                                                       part->capacity() - requiredStorageB,
                                                       part->capacity() / 2 );

    if ( m_isEfi )
    {
        setupEfiSystemPartitionSelector();
    }

    cDebug() << "Partition selected for Alongside.";

    updateNextEnabled();
}

void
ChoicePage::onEncryptWidgetStateChanged()
{
    EncryptWidget::Encryption state = m_encryptWidget->state();
    if ( m_config->installChoice() == InstallChoice::Erase )
    {
        if ( state == EncryptWidget::Encryption::Confirmed || state == EncryptWidget::Encryption::Disabled )
        {
            applyActionChoice( m_config->installChoice() );
        }
    }
    else if ( m_config->installChoice() == InstallChoice::Replace )
    {
        if ( m_beforePartitionBarsView && m_beforePartitionBarsView->selectionModel()->currentIndex().isValid()
             && ( state == EncryptWidget::Encryption::Confirmed || state == EncryptWidget::Encryption::Disabled ) )
        {
            doReplaceSelectedPartition( m_beforePartitionBarsView->selectionModel()->currentIndex() );
        }
    }
    updateNextEnabled();
}

void
ChoicePage::onHomeCheckBoxStateChanged()
{
    if ( m_config->installChoice() == InstallChoice::Replace
         && m_beforePartitionBarsView->selectionModel()->currentIndex().isValid() )
    {
        doReplaceSelectedPartition( m_beforePartitionBarsView->selectionModel()->currentIndex() );
    }
}

void
ChoicePage::onHybridBootloaderStateChanged()
{
    auto* gs = Calamares::JobQueue::instance()->globalStorage();
    const bool enabled = m_hybridBootloaderCheckBox->isChecked();
    gs->insert( "createHybridBootloaderLayout", enabled );
    gs->insert( "installHybridGRUB", enabled );

    // Erase mode owns the whole proposed layout, so refresh it immediately
    // to add or remove the ESP and BIOS Boot partitions in the preview.
    if ( m_config->installChoice() == InstallChoice::Erase )
    {
        onActionChanged();
    }
    else
    {
        updateNextEnabled();
    }
}

void
ChoicePage::onLeave()
{
    Calamares::GlobalStorage* gs = Calamares::JobQueue::instance()->globalStorage();
    const bool useLuksPassphrase = ( m_encryptWidget->state() == EncryptWidget::Encryption::Confirmed );
    const QString storedLuksPassphrase
        = useLuksPassphrase ? Calamares::String::obscure( m_encryptWidget->passphrase() ) : QString();
    gs->insert( "luksPassphrase", storedLuksPassphrase );

    if ( m_config->installChoice() == InstallChoice::Alongside )
    {
        if ( m_afterPartitionSplitterWidget->splitPartitionSize() >= 0
             && m_afterPartitionSplitterWidget->newPartitionSize() >= 0 )
        {
            doAlongsideApply();
        }
    }

    if ( m_isEfi
         && ( m_config->installChoice() == InstallChoice::Alongside
              || m_config->installChoice() == InstallChoice::Replace ) )
    {
        QList< Partition* > efiSystemPartitions = m_core->efiSystemPartitions();
        if ( efiSystemPartitions.count() == 1 )
        {
            PartitionInfo::setMountPoint(
                efiSystemPartitions.first(),
                Calamares::JobQueue::instance()->globalStorage()->value( "efiSystemPartition" ).toString() );
        }
        else if ( efiSystemPartitions.count() > 1 && m_efiComboBox )
        {
            PartitionInfo::setMountPoint(
                efiSystemPartitions.at( m_efiComboBox->currentIndex() ),
                Calamares::JobQueue::instance()->globalStorage()->value( "efiSystemPartition" ).toString() );
        }
        else
        {
            cError() << "cannot set up EFI system partition.\nESP count:" << efiSystemPartitions.count()
                     << "\nm_efiComboBox:" << m_efiComboBox;
        }
    }
    else  // installPath is then passed to the bootloader module for MBR setup
    {
        if ( !m_isEfi )
        {
            if ( m_config->autoSelectBootloaderTarget()
                 && selectedDevice()
                 && !SoftwareRAID::isRaidPath( selectedDevice()->deviceNode() ) )
            {
                syncBootLoaderWithSelectedDevice();
            }
            else if ( m_bootloaderComboBox.isNull() )
            {
                auto d_p = selectedDevice();
                if ( d_p )
                {
                    m_core->setBootLoaderInstallPath( d_p->deviceNode() );
                }
                else
                {
                    cWarning() << "No device selected for bootloader.";
                }
            }
            else
            {
                QVariant var = m_bootloaderComboBox->currentData( BootLoaderModel::BootLoaderPathRole );
                if ( !var.isValid() )
                {
                    return;
                }
                m_core->setBootLoaderInstallPath( var.toString() );
            }
        }
    }
}

void
ChoicePage::doAlongsideApply()
{
    Q_ASSERT( m_afterPartitionSplitterWidget->splitPartitionSize() >= 0 );
    Q_ASSERT( m_afterPartitionSplitterWidget->newPartitionSize() >= 0 );

    QMutexLocker locker( &m_coreMutex );

    QString path = m_beforePartitionBarsView->selectionModel()
                       ->currentIndex()
                       .data( PartitionModel::PartitionPathRole )
                       .toString();

    DeviceModel* dm = m_core->deviceModel();
    for ( int i = 0; i < dm->rowCount(); ++i )
    {
        Device* dev = dm->deviceForIndex( dm->index( i ) );
        Partition* candidate = findPartitionByPath( { dev }, path );
        if ( candidate )
        {
            qint64 firstSector = candidate->firstSector();
            qint64 oldLastSector = candidate->lastSector();
            qint64 newLastSector
                = firstSector + m_afterPartitionSplitterWidget->splitPartitionSize() / dev->logicalSize();

            m_core->resizePartition( dev, candidate, firstSector, newLastSector );
            m_core->layoutApply( dev,
                                 newLastSector + 2,
                                 oldLastSector,
                                 m_config->luksFileSystemType(),
                                 m_encryptWidget->passphrase(),
                                 candidate->parent(),
                                 candidate->roles() );
            m_core->dumpQueue();

            break;
        }
    }
}

void
ChoicePage::onPartitionToReplaceSelected( const QModelIndex& current, const QModelIndex& previous )
{
    Q_UNUSED( previous )
    if ( !current.isValid() )
    {
        return;
    }

    // Reset state on selection regardless of whether this will be used.
    m_reuseHomeCheckBox->setChecked( false );

    doReplaceSelectedPartition( current );
}

void
ChoicePage::doReplaceSelectedPartition( const QModelIndex& current )
{
    if ( !current.isValid() )
    {
        return;
    }

    // This will be deleted by the second lambda, below.
    QString* homePartitionPath = new QString();

    ScanningDialog::run(
        QtConcurrent::run(
            [ this, current, homePartitionPath ]( bool doReuseHomePartition )
            {
                QMutexLocker locker( &m_coreMutex );

                if ( m_core->isDirty() )
                {
                    m_core->revertDevice( selectedDevice() );
                }

                // if the partition is unallocated(free space), we don't replace it but create new one
                // with the same first and last sector
                Partition* selectedPartition
                    = static_cast< Partition* >( current.data( PartitionModel::PartitionPtrRole ).value< void* >() );
                if ( isPartitionFreeSpace( selectedPartition ) )
                {
                    //NOTE: if the selected partition is free space, we don't deal with
                    //      a separate /home partition at all because there's no existing
                    //      rootfs to read it from.
                    PartitionRole newRoles = PartitionRole( PartitionRole::Primary );
                    PartitionNode* newParent = selectedDevice()->partitionTable();

                    if ( selectedPartition->parent() )
                    {
                        Partition* parent = dynamic_cast< Partition* >( selectedPartition->parent() );
                        if ( parent && parent->roles().has( PartitionRole::Extended ) )
                        {
                            newRoles = PartitionRole( PartitionRole::Logical );
                            newParent = findPartitionByPath( { selectedDevice() }, parent->partitionPath() );
                        }
                    }

                    m_core->layoutApply( selectedDevice(),
                                         selectedPartition->firstSector(),
                                         selectedPartition->lastSector(),
                                         m_config->luksFileSystemType(),
                                         m_encryptWidget->passphrase(),
                                         newParent,
                                         newRoles );
                }
                else
                {
                    // We can't use the PartitionPtrRole because we need to make changes to the
                    // main DeviceModel, not the immutable copy.
                    QString partPath = current.data( PartitionModel::PartitionPathRole ).toString();
                    selectedPartition = findPartitionByPath( { selectedDevice() }, partPath );
                    if ( selectedPartition )
                    {
                        // Find out is the selected partition has a rootfs. If yes, then make the
                        // m_reuseHomeCheckBox visible and set its text to something meaningful.
                        homePartitionPath->clear();
                        for ( const OsproberEntry& osproberEntry : m_core->osproberEntries() )
                        {
                            if ( osproberEntry.path == partPath )
                            {
                                *homePartitionPath = osproberEntry.homePath;
                            }
                        }
                        if ( homePartitionPath->isEmpty() )
                        {
                            doReuseHomePartition = false;
                        }

                        Calamares::GlobalStorage* gs = Calamares::JobQueue::instance()->globalStorage();

                        PartitionActions::doReplacePartition( m_core,
                                                              selectedDevice(),
                                                              selectedPartition,
                                                              { gs->value( "defaultPartitionType" ).toString(),
                                                                m_config->replaceModeFilesystem(),
                                                                m_config->luksFileSystemType(),
                                                                m_encryptWidget->passphrase() } );
                        Partition* homePartition = findPartitionByPath( { selectedDevice() }, *homePartitionPath );

                        if ( homePartition && doReuseHomePartition )
                        {
                            PartitionInfo::setMountPoint( homePartition, "/home" );
                            gs->insert( "reuseHome", true );
                        }
                        else
                        {
                            gs->insert( "reuseHome", false );
                        }
                    }
                }
            },
            m_reuseHomeCheckBox->isChecked() ),
        [ this, homePartitionPath ]
        {
            m_reuseHomeCheckBox->setVisible( !homePartitionPath->isEmpty() );
            if ( !homePartitionPath->isEmpty() )
            {
                m_reuseHomeCheckBox->setText( tr( "Reuse %1 as home partition for %2", "@label" )
                                                  .arg( *homePartitionPath )
                                                  .arg( Calamares::Branding::instance()->shortProductName() ) );
            }
            delete homePartitionPath;

            if ( m_isEfi )
            {
                setupEfiSystemPartitionSelector();
            }

            updateNextEnabled();
            if ( !m_bootloaderComboBox.isNull() && m_bootloaderComboBox->currentIndex() < 0 )
            {
                Calamares::restoreSelectedBootLoader( *m_bootloaderComboBox, m_core->bootLoaderInstallPath() );
            }
        },
        this );
}

/**
 * @brief clear and then rebuild the contents of the preview widget
 *
 * The preview widget for the current disk is completely re-constructed
 * based on the on-disk state. This also triggers a rescan in the
 * PCM to get a Device* copy that's unaffected by subsequent PCM changes.
 */
void
ChoicePage::updateDeviceStatePreview()
{
    //FIXME: this needs to be made async because the rescan can block the UI thread for
    //       a while. --Teo 10/2015
    Device* currentDevice = selectedDevice();
    Q_ASSERT( currentDevice );
    QMutexLocker locker( &m_previewsMutex );

    cDebug() << "Updating partitioning state widgets.";
    qDeleteAll( m_previewBeforeFrame->children() );

    auto layout = m_previewBeforeFrame->layout();
    if ( layout )
    {
        layout->deleteLater();  // Doesn't like nullptr
    }

    layout = new QVBoxLayout;
    m_previewBeforeFrame->setLayout( layout );
    Calamares::unmarginLayout( layout );
    layout->setSpacing( 6 );

    PartitionBarsView::NestedPartitionsMode mode
        = Calamares::JobQueue::instance()->globalStorage()->value( "drawNestedPartitions" ).toBool()
        ? PartitionBarsView::DrawNestedPartitions
        : PartitionBarsView::NoNestedPartitions;
    m_beforePartitionBarsView = new PartitionBarsView( m_previewBeforeFrame );
    m_beforePartitionBarsView->setNestedPartitionsMode( mode );
    m_beforePartitionLabelsView = new PartitionLabelsView( m_previewBeforeFrame );
    m_beforePartitionLabelsView->setExtendedPartitionHidden( mode == PartitionBarsView::NoNestedPartitions );

    Device* deviceBefore = m_core->immutableDeviceCopy( currentDevice );

    PartitionModel* model = new PartitionModel( m_beforePartitionBarsView );
    model->init( deviceBefore, m_core->osproberEntries() );

    m_beforePartitionBarsView->setModel( model );
    m_beforePartitionLabelsView->setModel( model );

    // Make the bars and labels view use the same selectionModel.
    auto sm = m_beforePartitionLabelsView->selectionModel();
    m_beforePartitionLabelsView->setSelectionModel( m_beforePartitionBarsView->selectionModel() );
    if ( sm )
    {
        sm->deleteLater();
    }

    switch ( m_config->installChoice() )
    {
    case InstallChoice::Replace:
    case InstallChoice::Alongside:
        m_beforePartitionBarsView->setSelectionMode( QAbstractItemView::SingleSelection );
        m_beforePartitionLabelsView->setSelectionMode( QAbstractItemView::SingleSelection );
        break;
    case InstallChoice::NoChoice:
    case InstallChoice::Erase:
    case InstallChoice::Manual:
        m_beforePartitionBarsView->setSelectionMode( QAbstractItemView::NoSelection );
        m_beforePartitionLabelsView->setSelectionMode( QAbstractItemView::NoSelection );
    }

    layout->addWidget( m_beforePartitionBarsView );
    layout->addWidget( m_beforePartitionLabelsView );
}

/**
 * @brief rebuild the contents of the preview for the PCM-proposed state.
 *
 * No rescans here, this should be immediate.
 *
 * @param choice the chosen partitioning action.
 */
void
ChoicePage::updateActionChoicePreview( InstallChoice choice )
{
    Device* currentDevice = selectedDevice();
    Q_ASSERT( currentDevice );

    QMutexLocker locker( &m_previewsMutex );

    cDebug() << "Updating partitioning preview widgets.";
    qDeleteAll( m_previewAfterFrame->children() );

    auto oldlayout = m_previewAfterFrame->layout();
    if ( oldlayout )
    {
        oldlayout->deleteLater();
    }

    QVBoxLayout* layout = new QVBoxLayout;
    m_previewAfterFrame->setLayout( layout );
    Calamares::unmarginLayout( layout );
    layout->setSpacing( 6 );

    PartitionBarsView::NestedPartitionsMode mode
        = Calamares::JobQueue::instance()->globalStorage()->value( "drawNestedPartitions" ).toBool()
        ? PartitionBarsView::DrawNestedPartitions
        : PartitionBarsView::NoNestedPartitions;

    m_reuseHomeCheckBox->hide();
    Calamares::JobQueue::instance()->globalStorage()->insert( "reuseHome", false );

    switch ( choice )
    {
    case InstallChoice::Alongside:
    {
        if ( m_enableEncryptionWidget )
        {
            m_encryptWidget->show();
            if ( m_config->preCheckEncryption() && !m_preCheckActivated )
            {
                m_encryptWidget->setEncryptionCheckbox( true );
                m_preCheckActivated = true;
            }
        }
        m_previewBeforeLabel->setText( tr( "Current:", "@label" ) );
        m_selectLabel->setText( tr( "<strong>Select a partition to shrink, "
                                    "then drag the bottom bar to resize</strong>" ) );
        m_selectLabel->show();

        m_afterPartitionSplitterWidget = new PartitionSplitterWidget( m_previewAfterFrame );
        m_afterPartitionSplitterWidget->init( selectedDevice(), mode == PartitionBarsView::DrawNestedPartitions );
        layout->addWidget( m_afterPartitionSplitterWidget );

        QLabel* sizeLabel = new QLabel( m_previewAfterFrame );
        layout->addWidget( sizeLabel );
        sizeLabel->setWordWrap( true );

        if ( !m_isEfi
             && ( !m_config->autoSelectBootloaderTarget()
                  || SoftwareRAID::isRaidPath( currentDevice->deviceNode() ) ) )
        {
            layout->addWidget( createBootloaderPanel() );
        }

        connect( m_afterPartitionSplitterWidget,
                 &PartitionSplitterWidget::partitionResized,
                 this,
                 [ this, sizeLabel ]( const QString& path, qint64 size, qint64 sizeNext )
                 {
                     Q_UNUSED( path )
                     sizeLabel->setText(
                         tr( "%1 will be shrunk to %2MiB and a new "
                             "%3MiB partition will be created for %4.",
                             "@info, %1 is partition name, %4 is product name" )
                             .arg( m_beforePartitionBarsView->selectionModel()->currentIndex().data().toString() )
                             .arg( Calamares::BytesToMiB( size ) )
                             .arg( Calamares::BytesToMiB( sizeNext ) )
                             .arg( Calamares::Branding::instance()->shortProductName() ) );
                 } );

        m_previewAfterFrame->show();
        m_previewAfterLabel->show();

        SelectionFilter filter = []( const QModelIndex& index )
        {
            return PartUtils::canBeResized(
                static_cast< Partition* >( index.data( PartitionModel::PartitionPtrRole ).value< void* >() ),
                Logger::Once() );
        };
        m_beforePartitionBarsView->setSelectionFilter( filter );
        m_beforePartitionLabelsView->setSelectionFilter( filter );

        break;
    }
    case InstallChoice::Erase:
    case InstallChoice::Replace:
    {
        if ( shouldShowEncryptWidget( choice ) && !SoftwareRAID::isRaidPath( currentDevice->deviceNode() ) )
        {
            m_encryptWidget->show();
            if ( m_config->preCheckEncryption() && !m_preCheckActivated )
            {
                m_encryptWidget->setEncryptionCheckbox( true );
                m_preCheckActivated = true;
            }
        }
        m_previewBeforeLabel->setText( tr( "Current:", "@label" ) );
        m_afterPartitionBarsView = new PartitionBarsView( m_previewAfterFrame );
        m_afterPartitionBarsView->setNestedPartitionsMode( mode );
        m_afterPartitionLabelsView = new PartitionLabelsView( m_previewAfterFrame );
        m_afterPartitionLabelsView->setExtendedPartitionHidden( mode == PartitionBarsView::NoNestedPartitions );
        m_afterPartitionLabelsView->setCustomNewRootLabel(
            Calamares::Branding::instance()->string( Calamares::Branding::BootloaderEntryName ) );

        PartitionModel* model = m_core->partitionModelForDevice( selectedDevice() );

        // The QObject parents tree is meaningful for memory management here,
        // see qDeleteAll above.
        m_afterPartitionBarsView->setModel( model );
        m_afterPartitionLabelsView->setModel( model );
        m_afterPartitionBarsView->setSelectionMode( QAbstractItemView::NoSelection );
        m_afterPartitionLabelsView->setSelectionMode( QAbstractItemView::NoSelection );

        layout->addWidget( m_afterPartitionBarsView );
        layout->addWidget( m_afterPartitionLabelsView );

        if ( !m_isEfi
             && ( !m_config->autoSelectBootloaderTarget()
                  || SoftwareRAID::isRaidPath( currentDevice->deviceNode() ) ) )
        {
            layout->addWidget( createBootloaderPanel() );
        }

        m_previewAfterFrame->show();
        m_previewAfterLabel->show();

        if ( m_config->installChoice() == InstallChoice::Erase )
        {
            m_selectLabel->hide();
        }
        else
        {
            SelectionFilter filter = []( const QModelIndex& index )
            {
                return PartUtils::canBeReplaced(
                    static_cast< Partition* >( index.data( PartitionModel::PartitionPtrRole ).value< void* >() ),
                    Logger::Once() );
            };
            m_beforePartitionBarsView->setSelectionFilter( filter );
            m_beforePartitionLabelsView->setSelectionFilter( filter );

            m_selectLabel->show();
            m_selectLabel->setText( tr( "<strong>Select a partition to install on</strong>", "@label" ) );
        }

        break;
    }
    case InstallChoice::NoChoice:
    case InstallChoice::Manual:
        m_selectLabel->hide();
        m_previewAfterFrame->hide();
        m_previewBeforeLabel->setText( tr( "Current:", "@label" ) );
        m_previewAfterLabel->hide();
        m_encryptWidget->hide();
        break;
    }

    if ( m_isEfi
         && ( m_config->installChoice() == InstallChoice::Alongside
              || m_config->installChoice() == InstallChoice::Replace ) )
    {
        QHBoxLayout* efiLayout = new QHBoxLayout;
        layout->addLayout( efiLayout );
        m_efiLabel = new QLabel( m_previewAfterFrame );
        efiLayout->addWidget( m_efiLabel );
        m_efiComboBox = new QComboBox( m_previewAfterFrame );
        efiLayout->addWidget( m_efiComboBox );
        m_efiLabel->setBuddy( m_efiComboBox );
        m_efiComboBox->hide();
        efiLayout->addStretch();
    }

    // Also handle selection behavior on beforeFrame.
    QAbstractItemView::SelectionMode previewSelectionMode = QAbstractItemView::NoSelection;
    switch ( m_config->installChoice() )
    {
    case InstallChoice::Replace:
    case InstallChoice::Alongside:
        previewSelectionMode = QAbstractItemView::SingleSelection;
        break;
    case InstallChoice::NoChoice:
    case InstallChoice::Erase:
    case InstallChoice::Manual:
        previewSelectionMode = QAbstractItemView::NoSelection;
    }

    m_beforePartitionBarsView->setSelectionMode( previewSelectionMode );
    m_beforePartitionLabelsView->setSelectionMode( previewSelectionMode );

    updateNextEnabled();
}

void
ChoicePage::setupEfiSystemPartitionSelector()
{
    Q_ASSERT( m_isEfi );

    // Only the already existing ones:
    QList< Partition* > efiSystemPartitions = m_core->efiSystemPartitions();

    if ( efiSystemPartitions.count() == 0 )  //should never happen
    {
        m_efiLabel->setText( tr( "An EFI system partition cannot be found anywhere "
                                 "on this system. Please go back and use manual "
                                 "partitioning to set up %1.",
                                 "@info, %1 is product name" )
                                 .arg( Calamares::Branding::instance()->shortProductName() ) );
        updateNextEnabled();
    }
    else if ( efiSystemPartitions.count() == 1 )  //probably most usual situation
    {
        m_efiLabel->setText( tr( "The EFI system partition at %1 will be used for "
                                 "starting %2.",
                                 "@info, %1 is partition path, %2 is product name" )
                                 .arg( efiSystemPartitions.first()->partitionPath() )
                                 .arg( Calamares::Branding::instance()->shortProductName() ) );
    }
    else
    {
        m_efiComboBox->show();
        m_efiLabel->setText( tr( "EFI system partition:", "@label" ) );
        for ( int i = 0; i < efiSystemPartitions.count(); ++i )
        {
            Partition* efiPartition = efiSystemPartitions.at( i );
            m_efiComboBox->addItem( efiPartition->partitionPath(), i );

            // We pick an ESP on the currently selected device, if possible
            if ( efiPartition->devicePath() == selectedDevice()->deviceNode() && efiPartition->number() == 1 )
            {
                m_efiComboBox->setCurrentIndex( i );
            }
        }
    }
}

static inline void
force_uncheck( QButtonGroup* grp, PrettyRadioButton* button )
{
    button->hide();
    grp->setExclusive( false );
    button->setChecked( false );
    grp->setExclusive( true );
}

static inline QDebug&
operator<<( QDebug& s, PartitionIterator& it )
{
    s << ( ( *it ) ? ( *it )->deviceNode() : QString( "<null device>" ) );
    return s;
}

QString
describePartitionTypes( const QStringList& types )
{
    if ( types.empty() )
    {
        return QCoreApplication::translate(
            ChoicePage::staticMetaObject.className(), "any", "any partition-table type" );
    }
    if ( types.size() == 1 )
    {
        return types.first();
    }
    if ( types.size() == 2 )
    {
        return QCoreApplication::translate(
                   ChoicePage::staticMetaObject.className(), "%1 or %2", "partition-table types" )
            .arg( types.at( 0 ), types.at( 1 ) );
    }
    // More than two, rather unlikely
    return types.join( ", " );
}

/**
 * @brief ChoicePage::setupActions happens every time a new Device* is selected in the
 *      device picker. Sets up the text and visibility of the partitioning actions based
 *      on the currently selected Device*, bootloader and os-prober output.
 */
void
ChoicePage::setupActions()
{
    Logger::Once o;

    // This label describes the selected device. Clear messages left by the
    // previously selected device before calculating the new available actions.
    m_messageLabel->clear();
    m_messageLabel->hide();

    Device* currentDevice = selectedDevice();
    OsproberEntryList osproberEntriesForCurrentDevice = getOsproberEntriesForDevice( currentDevice );

    cDebug() << o << "Setting up actions for" << currentDevice->deviceNode() << "with"
             << osproberEntriesForCurrentDevice.count() << "entries.";

    if ( currentDevice->partitionTable() )
    {
        m_deviceInfoWidget->setPartitionTableType( currentDevice->partitionTable()->type() );
    }
    else
    {
        m_deviceInfoWidget->setPartitionTableType( PartitionTable::unknownTableType );
    }

    if ( m_config->allowManualPartitioning() )
    {
        m_somethingElseButton->show();
    }
    else
    {
        force_uncheck( m_grp, m_somethingElseButton );
    }

    bool atLeastOneCanBeResized = false;
    bool atLeastOneCanBeReplaced = false;
    bool atLeastOneIsMounted = false;  // Suppress 'erase' if so
    bool isInactiveRAID = false;
    bool matchTableType = false;

    if ( currentDevice->type() == Device::Type::SoftwareRAID_Device
         && static_cast< SoftwareRAID* >( currentDevice )->status() == SoftwareRAID::Status::Inactive )
    {
        cDebug() << Logger::SubEntry << "part of an inactive RAID device";
        isInactiveRAID = true;
    }

    PartitionTable::TableType tableType = PartitionTable::unknownTableType;
    if ( currentDevice->partitionTable() )
    {
        tableType = currentDevice->partitionTable()->type();
        matchTableType = m_config->acceptPartitionTableType( tableType );
    }

    bool containsLvmPv = false;  // Track if device contains LVM physical volumes
    bool containsNonLvmPartitions = false;  // Track if device has non-LVM partitions
    
    for ( auto it = PartitionIterator::begin( currentDevice ); it != PartitionIterator::end( currentDevice ); ++it )
    {
        if ( PartUtils::canBeResized( *it, o ) )
        {
            cDebug() << Logger::SubEntry << "contains resizable" << it;
            atLeastOneCanBeResized = true;
        }
        if ( PartUtils::canBeReplaced( *it, o ) )
        {
            cDebug() << Logger::SubEntry << "contains replaceable" << it;
            atLeastOneCanBeReplaced = true;
        }
        if ( ( *it )->isMounted() )
        {
            atLeastOneIsMounted = true;
        }
        // Check for LVM PV filesystem type
        if ( ( *it )->fileSystem().type() == FileSystem::Type::Lvm2_PV )
        {
            containsLvmPv = true;
            cDebug() << Logger::SubEntry << "contains LVM physical volume" << it;
        }
        else if ( !( *it )->roles().has( PartitionRole::Unallocated ) 
                  && ( *it )->fileSystem().type() != FileSystem::Type::Unknown
                  && ( *it )->fileSystem().type() != FileSystem::Type::Unformatted )
        {
            // This is a "real" partition with some filesystem (not empty space)
            containsNonLvmPartitions = true;
        }
    }

    m_osproberEntriesCount = osproberEntriesForCurrentDevice.count();
    if ( m_osproberEntriesCount == 0 )
    {
        m_osproberOneEntryName.clear();
        m_replaceButton->hide();
        m_alongsideButton->hide();
        m_grp->setExclusive( false );
        m_replaceButton->setChecked( false );
        m_alongsideButton->setChecked( false );
        m_grp->setExclusive( true );
    }
    else if ( m_osproberEntriesCount == 1 )
    {
        m_osproberOneEntryName = osproberEntriesForCurrentDevice.first().prettyName;
    }
    else
    {
        // osproberEntriesForCurrentDevice has at least 2 items.
        m_osproberOneEntryName.clear();
    }
    updateActionDescriptionsTr();

#ifdef DEBUG_PARTITION_UNSAFE
#ifdef DEBUG_PARTITION_BAIL_OUT
    // If things can't be broken, allow all the buttons
    atLeastOneCanBeReplaced = true;
    atLeastOneCanBeResized = true;
    atLeastOneIsMounted = false;
    isInactiveRAID = false;
#endif
#endif

    const bool isRaid = SoftwareRAID::isRaidPath( currentDevice->deviceNode() );
    bool supportedRaid1 = false;
    const bool installerCreatedRaid
        = Calamares::JobQueue::instance()->globalStorage()->value( "storageInstallerCreatedRaid" ).toString()
        == currentDevice->deviceNode();
    if ( isRaid )
    {
        for ( const QVariant& entry : Calamares::JobQueue::instance()
                                           ->globalStorage()
                                           ->value( "storageRaidSnapshot" )
                                           .toList() )
        {
            const QVariantMap array = entry.toMap();
            if ( array.value( "devicePath" ).toString() == currentDevice->deviceNode()
                 && array.value( "supportedNativeRaid1" ).toBool() )
            {
                supportedRaid1 = true;
                break;
            }
        }
        // RAID1 supports an explicit direct-filesystem automatic action, but
        // never alongside or replace (both imply nested partitioning).
        atLeastOneCanBeReplaced = false;
        atLeastOneCanBeResized = false;
        isInactiveRAID = true;
    }

    if ( atLeastOneCanBeReplaced )
    {
        m_replaceButton->show();
    }
    else
    {
        cDebug() << "No partitions available for replace-action.";
        force_uncheck( m_grp, m_replaceButton );
    }

    m_alongsideButton->setEnabled( m_config->partitionTool() != Config::PartitionTool::Parted );
    if ( atLeastOneCanBeResized )
    {
        m_alongsideButton->show();
    }
    else
    {
        cDebug() << "No partitions available for resize-action.";
        force_uncheck( m_grp, m_alongsideButton );
    }

    // Show erase button if:
    // 1. No partitions are mounted AND not an inactive RAID, OR
    // 2. The device contains LVM PVs (LVM setup needs special handling)
    bool showEraseButton = ( isRaid && supportedRaid1 && installerCreatedRaid && !atLeastOneIsMounted )
        || ( !isRaid && ( ( !atLeastOneIsMounted && !isInactiveRAID ) || containsLvmPv ) );

    if ( isRaid )
    {
        m_messageLabel->setText(
            supportedRaid1 && installerCreatedRaid
                ? tr( "This RAID1 was created from the two selected disks. Automatic installation will format "
                      "the array and use the independent boot partitions reserved on both disks." )
                : supportedRaid1
                ? tr( "This is an existing RAID1 array. Select one of its member disks to dismantle it for a "
                      "single-disk installation, or use “Select two disks for RAID1” to rebuild a two-disk array." )
                : tr( "This RAID array is not in a supported complete RAID1 state. Only manual inspection is allowed." ) );
        m_messageLabel->show();
        m_eraseButton->setText(
            tr( "<strong>Install on RAID1</strong><br/>Preserve the array and replace its direct filesystem." ) );
    }
    
    if ( showEraseButton )
    {
        if ( containsLvmPv )
        {
            cDebug() << Logger::SubEntry << "Enabling erase button for device containing LVM physical volume(s)";
        }
        m_eraseButton->show();
    }
    else
    {
        cDebug() << "No partitions ("
                 << "any-mounted?" << atLeastOneIsMounted << "is-raid?" << isInactiveRAID << ") for erase-action.";
        force_uncheck( m_grp, m_eraseButton );
    }

    bool isEfi = PartUtils::isEfiSystem();
    bool efiSystemPartitionFound = !m_core->efiSystemPartitions().isEmpty();

    if ( isEfi && !efiSystemPartitionFound )
    {
        cWarning() << "System is EFI but there's no EFI system partition, "
                      "DISABLING alongside and replace features.";
        m_alongsideButton->hide();
        m_replaceButton->hide();
    }

    if ( tableType != PartitionTable::unknownTableType && !matchTableType
         && !SoftwareRAID::isRaidPath( currentDevice->deviceNode() ) )
    {
        m_messageLabel->setText( tr( "This storage device already has an operating system on it, "
                                     "but the partition table <strong>%1</strong> is different from the "
                                     "needed <strong>%2</strong>.<br/>" )
                                     .arg( PartitionTable::tableTypeToName( tableType ) )
                                     .arg( describePartitionTypes( m_config->partitionTableTypes() ) ) );
        m_messageLabel->show();

        cWarning() << "Partition table" << PartitionTable::tableTypeToName( tableType )
                   << "does not match the requirement " << m_config->partitionTableTypes().join( ',' )
                   << ", ENABLING erase feature and DISABLING alongside, replace and manual features.";
        m_eraseButton->show();
        m_alongsideButton->hide();
        m_replaceButton->hide();
        m_somethingElseButton->hide();
        cDebug() << "Replace button suppressed because partition table type mismatch.";
        force_uncheck( m_grp, m_replaceButton );
    }

    if ( m_somethingElseButton->isHidden() && m_alongsideButton->isHidden() && m_replaceButton->isHidden()
         && m_eraseButton->isHidden() )
    {
        if ( atLeastOneIsMounted )
        {
            m_messageLabel->setText(
                tr( "This storage device has one of its partitions <strong>mounted</strong>.", "@info" ) );
        }
        else
        {
            m_messageLabel->setText(
                tr( "This storage device is a part of an <strong>inactive RAID</strong> device.", "@info" ) );
        }

        m_messageLabel->show();
        cWarning() << "No buttons available"
                   << "replaced?" << atLeastOneCanBeReplaced << "resized?" << atLeastOneCanBeResized
                   << "erased? (not-mounted and not-raid)" << !atLeastOneIsMounted << "and" << !isInactiveRAID;
    }
}

OsproberEntryList
ChoicePage::getOsproberEntriesForDevice( Device* device ) const
{
    OsproberEntryList eList;
    if ( !device )
    {
        return eList;
    }

    const QString deviceNode = device->deviceNode();
    for ( const OsproberEntry& entry : m_core->osproberEntries() )
    {
        const QString suffix = entry.path.startsWith( deviceNode ) ? entry.path.mid( deviceNode.size() ) : QString();
        const bool isDevice = entry.path == deviceNode;
        const bool isSataLikePartition = !suffix.isEmpty() && suffix.front().isDigit();
        const bool isPPartition = suffix.size() > 1 && suffix.front() == QLatin1Char( 'p' )
            && suffix.at( 1 ).isDigit();
        if ( isDevice || isSataLikePartition || isPPartition )
        {
            eList.append( entry );
        }
    }
    return eList;
}

bool
ChoicePage::isNextEnabled() const
{
    return m_nextEnabled;
}

bool
ChoicePage::calculateNextEnabled() const
{
    if ( m_config->installChoice() == InstallChoice::Alongside
         && m_config->partitionTool() == Config::PartitionTool::Parted )
    {
        return false;
    }
    auto sm_p = m_beforePartitionBarsView ? m_beforePartitionBarsView->selectionModel() : nullptr;

    switch ( m_config->installChoice() )
    {
    case InstallChoice::NoChoice:
        cDebug() << "No partitioning choice has been made yet";
        return false;
    case InstallChoice::Replace:
    case InstallChoice::Alongside:
        if ( !( sm_p && sm_p->currentIndex().isValid() ) )
        {
            cDebug() << "No partition selected for alongside or replace";
            return false;
        }
        break;
    case InstallChoice::Erase:
    case InstallChoice::Manual:
        // Nothing to check for these
        break;
    }

    if ( m_isEfi
         && ( m_config->installChoice() == InstallChoice::Alongside
              || m_config->installChoice() == InstallChoice::Replace ) )
    {
        if ( m_core->efiSystemPartitions().count() == 0 )
        {
            cDebug() << "No EFI partition for alongside or replace";
            return false;
        }
    }

    // You can have an invisible encryption checkbox, which is
    // still checked -- then do the encryption.
    if ( m_config->installChoice() != InstallChoice::Manual
         && ( m_encryptWidget->isVisible() || m_encryptWidget->isEncryptionCheckboxChecked() ) )
    {
        switch ( m_encryptWidget->state() )
        {
        case EncryptWidget::Encryption::Unconfirmed:
            cDebug() << "No passphrase provided or passphrase mismatch.";
            return false;
        case EncryptWidget::Encryption::Disabled:
        case EncryptWidget::Encryption::Confirmed:
            // Checkbox not checked, **or** passphrases match
            break;
        }
    }

    return true;
}

void
ChoicePage::updateNextEnabled()
{
    bool enabled = calculateNextEnabled();

    if ( enabled != m_nextEnabled )
    {
        m_nextEnabled = enabled;
        Q_EMIT nextStatusChanged( enabled );
    }
}

void
ChoicePage::updateSwapChoicesTr()
{
    if ( !m_eraseSwapChoiceComboBox )
    {
        return;
    }

    static_assert( SwapChoice::NoSwap == 0, "Enum values out-of-sync" );
    for ( int index = 0; index < m_eraseSwapChoiceComboBox->count(); ++index )
    {
        bool ok = false;
        int value = 0;

        switch ( value = m_eraseSwapChoiceComboBox->itemData( index ).toInt( &ok ) )
        {
        // case 0:
        case SwapChoice::NoSwap:
            // toInt() returns 0 on failure, so check for ok
            if ( ok )  // It was explicitly set to 0
            {
                m_eraseSwapChoiceComboBox->setItemText( index, tr( "No swap", "@label" ) );
            }
            else
            {
                cWarning() << "Box item" << index << m_eraseSwapChoiceComboBox->itemText( index )
                           << "has non-integer role.";
            }
            break;
        case SwapChoice::ReuseSwap:
            m_eraseSwapChoiceComboBox->setItemText( index, tr( "Reuse swap", "@label" ) );
            break;
        case SwapChoice::SmallSwap:
            m_eraseSwapChoiceComboBox->setItemText( index, tr( "Swap (no Hibernate)", "@label" ) );
            break;
        case SwapChoice::FullSwap:
            m_eraseSwapChoiceComboBox->setItemText( index, tr( "Swap (with Hibernate)", "@label" ) );
            break;
        case SwapChoice::SwapFile:
            m_eraseSwapChoiceComboBox->setItemText( index, tr( "Swap to file", "@label" ) );
            break;
        default:
            cWarning() << "Box item" << index << m_eraseSwapChoiceComboBox->itemText( index ) << "has role" << value;
        }
    }
}

void
ChoicePage::updateChoiceButtonsTr()
{
    if ( m_somethingElseButton )
    {
        m_somethingElseButton->setText( tr( "<strong>Manual partitioning</strong><br/>"
                                            "You can create or resize partitions yourself." ) );
    }
}

int
ChoicePage::lastSelectedDeviceIndex()
{
    return m_lastSelectedDeviceIndex;
}

void
ChoicePage::setLastSelectedDeviceIndex( int index )
{
    if ( !m_core || !m_core->deviceModel() || index < 0 || index >= m_core->deviceModel()->rowCount() )
    {
        return;
    }

    m_lastSelectedDeviceIndex = index;
    if ( Device* device = m_core->deviceModel()->deviceForIndex( m_core->deviceModel()->index( index, 0 ) ) )
    {
        m_lastSelectedDevicePath = device->deviceNode();
        m_lastSelectedDeviceIdentity = PartitionStorage::stableIdentity( device );
    }
    m_drivesCombo->setCurrentIndex( m_lastSelectedDeviceIndex );
}

QWidget*
ChoicePage::createBootloaderPanel()
{
    QWidget* panelWidget = new QWidget;

    QHBoxLayout* mainLayout = new QHBoxLayout;
    panelWidget->setLayout( mainLayout );
    mainLayout->setContentsMargins( 0, 0, 0, 0 );
    QLabel* widgetLabel = new QLabel( panelWidget );
    mainLayout->addWidget( widgetLabel );
    widgetLabel->setText( tr( "Bootloader location:", "@label" ) );

    QComboBox* comboForBootloader = new QComboBox( panelWidget );
    comboForBootloader->setModel( m_core->bootLoaderModel() );
    const QVariant initialBootPath = comboForBootloader->currentData( BootLoaderModel::BootLoaderPathRole );
    if ( initialBootPath.isValid() )
    {
        m_core->setBootLoaderInstallPath( initialBootPath.toString() );
    }

    // When the chosen bootloader device changes, we update the choice in the PCM
    connect( comboForBootloader,
             QOverload< int >::of( &QComboBox::currentIndexChanged ),
             this,
             [ this ]( int newIndex )
             {
                 QComboBox* bootloaderCombo = qobject_cast< QComboBox* >( sender() );
                 if ( bootloaderCombo )
                 {
                     QVariant var = bootloaderCombo->itemData( newIndex, BootLoaderModel::BootLoaderPathRole );
                     if ( !var.isValid() )
                     {
                         return;
                     }
                     m_core->setBootLoaderInstallPath( var.toString() );
                 }
             } );
    m_bootloaderComboBox = comboForBootloader;

    connect( m_core->bootLoaderModel(),
             &QAbstractItemModel::modelReset,
             [ this ]()
             {
                 if ( !m_bootloaderComboBox.isNull() )
                 {
                     Calamares::restoreSelectedBootLoader( *m_bootloaderComboBox, m_core->bootLoaderInstallPath() );
                 }
             } );
    connect(
        m_core,
        &PartitionCoreModule::deviceReverted,
        this,
        [ this ]( Device* )
        {
            if ( !m_bootloaderComboBox.isNull() )
            {
                if ( m_bootloaderComboBox->model() != m_core->bootLoaderModel() )
                {
                    m_bootloaderComboBox->setModel( m_core->bootLoaderModel() );
                }

                Calamares::restoreSelectedBootLoader( *m_bootloaderComboBox, m_core->bootLoaderInstallPath() );
            }
        },
        Qt::QueuedConnection );
    // ^ Must be Queued so it's sure to run when the widget is already visible.

    mainLayout->addWidget( m_bootloaderComboBox );
    widgetLabel->setBuddy( m_bootloaderComboBox );
    mainLayout->addStretch();

    return panelWidget;
}

void
ChoicePage::syncBootLoaderWithSelectedDevice()
{
    if ( m_isEfi || !m_config->autoSelectBootloaderTarget() )
    {
        return;
    }

    Device* device = selectedDevice();
    if ( !device )
    {
        cWarning() << "Cannot synchronize bootloader target without a selected system disk.";
        return;
    }

    // RAID installations have a separately validated, possibly multi-disk
    // boot plan. Never replace that plan with the virtual md device path.
    if ( SoftwareRAID::isRaidPath( device->deviceNode() ) )
    {
        return;
    }

    auto* queue = Calamares::JobQueue::instance();
    auto* storage = queue ? queue->globalStorage() : nullptr;
    if ( storage && !storage->value( "storageDeferredRaid1Create" ).toMap().isEmpty() )
    {
        return;
    }

    cDebug() << "Automatically selecting system disk for BIOS bootloader:" << device->deviceNode();
    m_core->setBootLoaderInstallPath( device->deviceNode() );
}

bool
ChoicePage::shouldShowEncryptWidget( Config::InstallChoice choice ) const
{
    bool suitableFS = true;
    if ( !m_config->allowZfsEncryption()
         && ( ( m_eraseFsTypesChoiceComboBox && m_eraseFsTypesChoiceComboBox->isVisible()
                && m_eraseFsTypesChoiceComboBox->currentText() == "zfs" )
              || ( m_replaceFsTypesChoiceComboBox && m_replaceFsTypesChoiceComboBox->isVisible()
                   && m_replaceFsTypesChoiceComboBox->currentText() == "zfs" ) ) )
    {
        suitableFS = false;
    }

    const bool suitableChoice
        = choice == InstallChoice::Erase || choice == InstallChoice::Alongside || choice == InstallChoice::Replace;
    return suitableChoice && m_enableEncryptionWidget && suitableFS;
}

void
ChoicePage::syncPartitionTool()
{
    {
        const QSignalBlocker blocker( m_partitionToolCombo );
        m_partitionToolCombo->setCurrentIndex(
            m_partitionToolCombo->findData( QVariant::fromValue( m_config->partitionTool() ) ) );
    }
    const bool parted = m_config->partitionTool() == Config::PartitionTool::Parted;
    m_alongsideButton->setEnabled( !parted );
    updateAlongsideDescription();

    const QString blockedMessage = tr( "parted mode does not support installing alongside an existing system. "
                                       "Switch to sfdisk to use this option." );
    if ( parted && m_config->installChoice() == InstallChoice::Alongside )
    {
        checkInstallChoiceRadioButton( InstallChoice::NoChoice );
        m_config->setInstallChoice( InstallChoice::NoChoice );
        if ( m_beforePartitionBarsView && m_beforePartitionBarsView->selectionModel() && selectedDevice() )
        {
            applyActionChoice( InstallChoice::NoChoice );
        }
        m_messageLabel->setText( blockedMessage );
        m_messageLabel->show();
    }
    else if ( !parted && m_messageLabel->text() == blockedMessage )
    {
        m_messageLabel->clear();
        m_messageLabel->hide();
    }

    updateNextEnabled();
}

void
ChoicePage::updateAlongsideDescription()
{
    if ( !m_alongsideButton )
    {
        return;
    }
    QString description = tr( "<strong>Install alongside</strong><br/>"
                               "The installer will shrink a partition to make room for %1." )
                              .arg( Calamares::Branding::instance()->shortVersionedName() );
    if ( m_config->partitionTool() == Config::PartitionTool::Parted )
    {
        description += QStringLiteral( "<br/>" )
            + tr( "parted mode does not support installing alongside an existing system. Switch to sfdisk to use this option." );
    }
    m_alongsideButton->setText( description );
}

void
ChoicePage::updateActionDescriptionsTr()
{
    updateAlongsideDescription();
    if ( m_osproberEntriesCount == 0 )
    {
        cDebug() << "Setting texts for 0 osprober entries";
        m_messageLabel->setText( tr( "This storage device does not seem to have an operating system on it. "
                                     "What would you like to do?<br/>"
                                     "You will be able to review and confirm your choices "
                                     "before any change is made to the storage device." ) );

        m_eraseButton->setText( tr( "<strong>Erase disk</strong><br/>"
                                    "This will <font color=\"red\">delete</font> all data "
                                    "currently present on the selected storage device." ) );

        m_replaceButton->setText( tr( "<strong>Replace a partition</strong><br/>"
                                      "Replaces a partition with %1." )
                                      .arg( Calamares::Branding::instance()->shortVersionedName() ) );
    }
    if ( m_osproberEntriesCount == 1 )
    {
        if ( !m_osproberOneEntryName.isEmpty() )
        {
            cDebug() << "Setting texts for 1 non-empty osprober entry";
            m_messageLabel->setText( tr( "This storage device has %1 on it. "
                                         "What would you like to do?<br/>"
                                         "You will be able to review and confirm your choices "
                                         "before any change is made to the storage device." )
                                         .arg( m_osproberOneEntryName ) );

            m_eraseButton->setText( tr( "<strong>Erase disk</strong><br/>"
                                        "This will <font color=\"red\">delete</font> all data "
                                        "currently present on the selected storage device." ) );

            m_replaceButton->setText( tr( "<strong>Replace a partition</strong><br/>"
                                          "Replaces a partition with %1." )
                                          .arg( Calamares::Branding::instance()->shortVersionedName() ) );
        }
        else
        {
            cDebug() << "Setting texts for 1 empty osprober entry";
            m_messageLabel->setText( tr( "This storage device already has an operating system on it. "
                                         "What would you like to do?<br/>"
                                         "You will be able to review and confirm your choices "
                                         "before any change is made to the storage device." ) );

            m_eraseButton->setText( tr( "<strong>Erase disk</strong><br/>"
                                        "This will <font color=\"red\">delete</font> all data "
                                        "currently present on the selected storage device." ) );

            m_replaceButton->setText( tr( "<strong>Replace a partition</strong><br/>"
                                          "Replaces a partition with %1." )
                                          .arg( Calamares::Branding::instance()->shortVersionedName() ) );
        }
    }
    if ( m_osproberEntriesCount >= 2 )
    {
        cDebug() << "Setting texts for >= 2 osprober entries";

        m_messageLabel->setText( tr( "This storage device has multiple operating systems on it. "
                                     "What would you like to do?<br/>"
                                     "You will be able to review and confirm your choices "
                                     "before any change is made to the storage device." ) );

        m_eraseButton->setText( tr( "<strong>Erase disk</strong><br/>"
                                    "This will <font color=\"red\">delete</font> all data "
                                    "currently present on the selected storage device." ) );

        m_replaceButton->setText( tr( "<strong>Replace a partition</strong><br/>"
                                      "Replaces a partition with %1." )
                                      .arg( Calamares::Branding::instance()->shortVersionedName() ) );
    }
    if ( m_osproberEntriesCount < 0 )
    {
        cWarning() << "Invalid osprober count, labels and buttons not updated.";
    }
}
