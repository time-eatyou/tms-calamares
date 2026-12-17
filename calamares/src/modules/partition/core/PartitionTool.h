/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef CALAMARES_PARTITION_TOOL_H
#define CALAMARES_PARTITION_TOOL_H

#include "GlobalStorage.h"
#include "JobQueue.h"

namespace PartitionTool
{

inline bool
isPartedSelected()
{
    const auto* storage = Calamares::JobQueue::instanceGlobalStorage();
    return storage && storage->value( "partitionTool" ).toString().compare( "parted", Qt::CaseInsensitive ) == 0;
}

inline QString
currentToolName()
{
    return isPartedSelected() ? QStringLiteral( "parted" ) : QStringLiteral( "sfdisk" );
}

}  // namespace PartitionTool

#endif
