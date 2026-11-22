/* projector - drives the social projections (storage_project.c): a small
 * thread that asks the single writer, as a metadata job inside its batch
 * transaction, to apply the queued projection changes in bounded steps.
 * Off unless projections are on (projections = 1, or acquire = 1). */
#ifndef PROJECTOR_H_
#define PROJECTOR_H_

#include <stdbool.h>
#include <stdint.h>

void projector_configure(bool on);
bool projector_start(void);     /* after the writer started */
void projector_stop(void);      /* before the writer stops */

typedef struct { unsigned long long steps, applied, errors; int64_t applied_seq; } projector_stats_t;
void projector_stats(projector_stats_t *out);

#endif
