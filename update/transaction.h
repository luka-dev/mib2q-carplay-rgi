#ifndef MOD_UPDATE_TRANSACTION_H
#define MOD_UPDATE_TRANSACTION_H

#include <stdint.h>
#include <sys/types.h>

#define TX_BYTES 917504

enum tx_phase { TX_IDLE, TX_RESTART, TX_DONE, TX_RECOVERY };

struct tx_state {
    char version[65], hash[65], history[4][128];
    int rollback;
    enum tx_phase phase;
    uint64_t generation;
    char previous[65];
};

/* All calls return zero on success. Use a single serialized executor.
 * The directory is provisioned locally. Never accept its name over IPC.
 * Only the trusted installer may enroll an independently verified baseline. */
int tx_init(const char *dir, const char *version, const char *hash);
int tx_open(const char *dir, struct tx_state *out);
/* Re-read evidence without making journal repairs or removing files. */
int tx_status(const char *dir, const struct tx_state *expected);

/* Supply the exact snapshot reviewed by the user. Package verification and
 * one-shot consent belong to the caller. The borrowed descriptor must contain
 * the authenticated atlas at offset. The guard must return exactly 1 both at
 * preparation and at the final fence. Re-open after any attempted mutation. */
int tx_install(const char *dir, const struct tx_state *before, int fd, off_t offset,
               const char *target, const char *target_hash,
               int (*guard)(void *, int final), void *context);
int tx_rollback(const char *dir, const struct tx_state *before,
                int (*guard)(void *, int final), void *context);

/* Trusted startup acknowledgement only. Never infer it from tx_open. */
int tx_boot(const char *dir, const struct tx_state *before);

#endif
