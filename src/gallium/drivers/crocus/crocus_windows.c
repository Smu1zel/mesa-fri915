/* SPDX-License-Identifier: MIT */
/* In place of crocus_monitor.c and crocus_performance_query.c. Performance counters need the
 * kernel driver of Linux, and Gen 4 has none that Mesa knows.
 */
#include <stdlib.h>

#include "crocus_context.h"
#include "crocus_monitor.h"
#include "crocus_perf.h"

int
crocus_get_monitor_info(struct pipe_screen *pscreen, unsigned index,
                        struct pipe_driver_query_info *info)
{
   return 0;
}

int
crocus_get_monitor_group_info(struct pipe_screen *pscreen, unsigned index,
                              struct pipe_driver_query_group_info *info)
{
   return 0;
}

struct crocus_monitor_object *
crocus_create_monitor_object(struct crocus_context *ice, unsigned num_queries,
                             unsigned *query_types)
{
   return NULL;
}

void
crocus_destroy_monitor_object(struct pipe_context *ctx,
                              struct crocus_monitor_object *monitor)
{
}

bool
crocus_begin_monitor(struct pipe_context *ctx, struct crocus_monitor_object *monitor)
{
   return false;
}

bool
crocus_end_monitor(struct pipe_context *ctx, struct crocus_monitor_object *monitor)
{
   return false;
}

bool
crocus_get_monitor_result(struct pipe_context *ctx, struct crocus_monitor_object *monitor,
                          bool wait, union pipe_numeric_type_union *result)
{
   return false;
}

void
crocus_init_perfquery_functions(struct pipe_context *ctx)
{
}

void
intel_perf_free(struct intel_perf_config *perf_cfg)
{
}

void
intel_perf_free_context(struct intel_perf_context *perf_ctx)
{
}
