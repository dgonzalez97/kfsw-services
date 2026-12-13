#ifndef KFSW_FBO_INTERNAL_H
#define KFSW_FBO_INTERNAL_H

#include <stdint.h>

#include <kfsw/services/event.h>

/* Events recorded by this service. IDs are never reused. */
#define KFSW_FBO_EVENT_STARTED 1U
#define KFSW_FBO_EVENT_LINE_FAILED 2U
#define KFSW_FBO_EVENT_FINISHED 3U
#define KFSW_FBO_EVENT_RELEASED 4U
#define KFSW_FBO_EVENT_OVERDUE 5U
#define KFSW_FBO_EVENT_CLOCK_STEP 6U
#define KFSW_FBO_EVENT_INTERLEAVED 7U
/* A relative entry was waiting when the node reset; it will not run. */
#define KFSW_FBO_EVENT_DROPPED 8U
/* A release was running when the node reset; it will not run again. */
#define KFSW_FBO_EVENT_INTERRUPTED 9U
/* The saved queue could not be read and was ignored. */
#define KFSW_FBO_EVENT_RECORD_IGNORED 10U

/** Read the same UTC clock used by local clock set/get. */
int kfsw_fbo_clock_seconds(int64_t *seconds);

/**
 * The queue's own reading of the same clock. Separate from a procedure's wait
 * so the two can be driven independently in a test.
 */
int kfsw_fbo_schedule_clock_seconds(int64_t *seconds);

/** Record one line's outcome against the running procedure. */
void kfsw_fbo_count_line(uint16_t line, int outcome);

/** Record one line a guard decided was not for this run. */
void kfsw_fbo_count_skipped(uint16_t line);

/** Emit one service event carrying a line number or an entry index. */
void kfsw_fbo_note(uint16_t id, enum kfsw_event_severity severity, uint16_t detail);

/** Check the scheduler latency range and current command timeout floor without applying it. */
int kfsw_fbo_schedule_check_latency_s(uint32_t seconds);

#if CONFIG_KFSW_FBO_SCHEDULE_PERSIST
/**
 * Empty the queue and load the saved one, settling what a reset did to each
 * entry. Returns 0, also when nothing was saved, or a negative errno when the
 * record was refused and the queue left empty.
 */
int kfsw_fbo_schedule_reload(void);
#endif

/** Load the saved queue and start the release thread. Called once from kfsw_fbo_init(). */
void kfsw_fbo_schedule_init(void);

#endif
