/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PARTITION_DEVICE_IDENTITY_H
#define PARTITION_DEVICE_IDENTITY_H

#include <QString>

class Device;

namespace PartitionStorage
{

/**
 * Return the strongest identity available for a block device in the current
 * probe. The value is deliberately namespaced (wwid:/serial:/by-id:/md:/dm:/vm-slot:)
 * and returns an empty value when no persistent identity is available. Virtual
 * disks without a serial may use the VM UUID together with their controller
 * slot, which remains stable across a guest rescan and device-node renaming.
 */
QString stableIdentity( const Device* device );
QString stableIdentityForNode( const QString& deviceNode );

/** Pure helper used by stableIdentityForNode() and its regression tests. */
QString virtualDiskIdentity( const QString& systemVendor,
                             const QString& productName,
                             const QString& productUuid,
                             const QString& byPathEntry );

}  // namespace PartitionStorage

#endif  // PARTITION_DEVICE_IDENTITY_H
