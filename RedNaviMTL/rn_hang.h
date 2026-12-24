// What the plug-in was doing when the GPU stopped, and what the card said about it.
//
// Plain C, without Objective-C and without IOKit, so that the host can test it. The state of the card is read by the caller and handed over
// as text; the description of the command buffer is written by the caller through a callback, because the records of a command buffer live in
// Objective-C objects.
#ifndef REDNAVI_RN_HANG_H
#define REDNAVI_RN_HANG_H

#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RN_HANG_HISTORY 64            // the submissions whose digest is kept
#define RN_HANG_TEXT 512              // the length of one digest
#define RN_HANG_STATE_LINES 128       // the lines of the state of the card
#define RN_HANG_STATE_TEXT 256        // the length of one line of the state

// The description of the command buffer that is in flight. The caller writes it into the file of the dump.
typedef void (*rn_hang_describe_fn)(void *ctx, void *records, FILE *out);

typedef struct rn_hang rn_hang;

rn_hang *rn_hang_create(void);
void rn_hang_destroy(rn_hang *h);

// The command buffer that is in flight. Its records are alive while the commit waits for the GPU, so that the description of the command
// buffer that hung can be written at the moment the wait gives up.
void rn_hang_set_current(rn_hang *h, void *records);
void rn_hang_clear_current(rn_hang *h);
uint64_t rn_hang_current_number(const rn_hang *h);

// Forgets the lines of the state of the card, so that a second hang in the same process does not keep the lines of the first one.
void rn_hang_clear_state(rn_hang *h);

// One line of the state of the card, read by the caller out of the IORegistry of the probe.
void rn_hang_state(rn_hang *h, const char *name, const char *value);

// The digest of a submission that was made. The last RN_HANG_HISTORY of them are kept, with the number the recorder gave them.
void rn_hang_submit(rn_hang *h, const char *digest);

// The dump: the header, the state of the card, the description of the command buffer in flight and the digests of the last submissions, in a
// file under `dir`. The name of the file is returned, or NULL when the file could not be written.
const char *rn_hang_dump(rn_hang *h, const char *dir, uint64_t serial, const char *wait_path, int wait_result, int recovered,
                         rn_hang_describe_fn describe, void *ctx);

// Formats a compact single-line summary of key card fault/queue state lines and recent submission digests
// into `out`, so sandboxed processes (e.g. WindowServer) can always emit it via os_log_fault.
size_t rn_hang_summary(rn_hang *h, char *out, size_t size);

#ifdef __cplusplus
}
#endif

#endif
