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
 * probe. The value is deliberately namespaced (wwid:/serial:/by-id:/node:)
 * so a weaker fallback can never compare equal to a stronger identity.
 */
QString stableIdentity( const Device* device );
QString stableIdentityForNode( const QString& deviceNode );

}  // namespace PartitionStorage

#endif  // PARTITION_DEVICE_IDENTITY_H
