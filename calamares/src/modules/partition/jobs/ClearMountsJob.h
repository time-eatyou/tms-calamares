/* === This file is part of Calamares - <https://calamares.io> ===
 *
 *   SPDX-FileCopyrightText: 2014-2015 Teo Mrnjavac <teo@kde.org>
 *   SPDX-License-Identifier: GPL-3.0-or-later
 *
 *   Calamares is Free Software: see the License-Identifier above.
 *
 */

#ifndef CLEARMOUNTSJOB_H
#define CLEARMOUNTSJOB_H

#include "Job.h"

class Device;

/**
 * This job tries to free all mounts for the given device, so partitioning
 * operations can proceed.
 *
 * - partitions on the device are unmounted
 * - mounted partitions and active swap on the target are released
 * - kernel holders are checked before and after release
 *
 * The job is deliberately scoped to the target device and its direct
 * partitions. It does not close unrelated LUKS/LVM mappings or rewrite swap
 * signatures. Active RAID members and arrays are rejected.
 *
 */
class ClearMountsJob : public Calamares::Job
{
    Q_OBJECT
public:
    /** @brief Creates a job freeing mounts on @p device
     *
     * No ownership is transferred; the @p device is used only to access
     * the device node (name).
     */
    explicit ClearMountsJob( Device* device );

    QString prettyName() const override;
    QString prettyStatusMessage() const override;
    Calamares::JobResult exec() override;

    ///@brief Kept for API compatibility; unrelated mapper devices are never touched.
    void setMapperExceptions( const QStringList& names ) { m_mapperExceptions = names; }

private:
    const QString m_deviceNode;
    QStringList m_mapperExceptions;
};

#endif  // CLEARMOUNTSJOB_H
