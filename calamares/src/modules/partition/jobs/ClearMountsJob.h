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

#include <QVariantMap>

class Device;

/**
 * This job tries to free all mounts for the given device, so partitioning
 * operations can proceed.
 *
 * - partitions on the device are unmounted
 * - mounted partitions and active swap on the target are released
 * - kernel holders are checked before and after release
 *
 * Release scope comes from the actual jobs. Holders can be released only
 * when all their providers are in scope; unrelated mappings and signatures
 * are preserved. RAID members are rejected, while a direct RAID1 filesystem
 * requires an independently validated installation and boot plan.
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
    explicit ClearMountsJob( const QString& deviceNode );
    void setAffectedPaths( const QStringList& paths ) { m_affectedPaths = paths; m_wholeDevice = false; }

    /// Allow releasing holders above one pre-validated IMSM volume. The RAID
    /// devices themselves are stopped by the following deferred RAID job.
    void setImsmReleasePlan( const QVariantMap& plan ) { m_imsmReleasePlan = plan; }

    QString prettyName() const override;
    QString prettyStatusMessage() const override;
    Calamares::JobResult exec() override;

    ///@brief Names of mappings that must not be released.
    void setMapperExceptions( const QStringList& names ) { m_mapperExceptions = names; }

private:
    const QString m_deviceNode;
    QStringList m_mapperExceptions;
    QStringList m_affectedPaths;
    QVariantMap m_imsmReleasePlan;
    bool m_wholeDevice = true;
};

#endif  // CLEARMOUNTSJOB_H
