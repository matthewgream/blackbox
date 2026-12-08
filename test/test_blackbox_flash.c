/* test_blackbox_flash — exercises the ESP_FLASH backend on the host against a RAM-backed mock of
 * esp_partition (test/mock/esp_partition.h). Unity build: the implementation lives in THIS TU so it
 * shares the mock's single static partition buffer. Validates round-trip, circular wrap + eviction,
 * and boot recovery. Build via `make test-flash`.
 * SPDX-License-Identifier: CC-BY-NC-SA-4.0 */
#define MOCK_PART_SECTORS 4                 /* 4 × 4 KB — small, so wrap/eviction hit within the test */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <assert.h>

int test_clock(char *o, size_t n);         /* BLACKBOX_CLOCK hook (named via -D) */
#include "blackbox.h"                       /* BLACKBOX_PERSIST=ESP_FLASH + IMPLEMENTATION via -D; pulls in the mock */

int test_clock(char *o, size_t n) { static unsigned seq = 1000; return snprintf(o, n, "%u:%u", seq++, 7u); }

typedef struct { uint8_t reason; uint16_t idx; } evt_t;
static int enc_evt(const blackbox_struct_config_t *sc, const void *d, char *o, size_t n) {
    (void)sc; const evt_t *e = (const evt_t *)d; return snprintf(o, n, "%u,%u", e->reason, e->idx);
}
static const blackbox_struct_config_t cfg_evt = { "LC", enc_evt, NULL };

/* line = "LC,<clock>,<reason>,<idx>" — idx is the field after the 3rd comma (clock holds no comma). */
static int line_idx(const char *line) {
    int c = 0;
    for (const char *p = line; *p; p++)
        if (*p == ',' && ++c == 3) return atoi(p + 1);
    return -1;
}

int main(void) {
    mock_part_reset();                                     /* virgin flash */
    static char pool[2048];
    blackbox_config_t cfg = {
        .pool = pool, .pool_sz = sizeof pool, .flush = BLACKBOX_FLUSH_MANUAL,
        .persist_arg = "diag", .enabled = true,
    };
    blackbox_handle_t h;
    assert(blackbox_init(&h, &cfg) == 0);
    blackbox_clear(&h);
    blackbox_status_t st; blackbox_status(&h, &st);
    assert(st.count == 0);

    /* round-trip: insert, flush to flash, pull back oldest→newest in order */
    for (int i = 0; i < 10; i++) { evt_t e = { (uint8_t)i, (uint16_t)i }; assert(blackbox_insert(&h, &cfg_evt, &e) == 0); }
    assert(blackbox_flush(&h) == 0);
    blackbox_status(&h, &st);
    assert(st.count == 10);
    { size_t cur = 0; char line[BLACKBOX_LINE_MAX]; int k = 0;
      while (blackbox_pull(&h, &cur, line, sizeof line) > 0) { assert(line_idx(line) == k); k++; }
      assert(k == 10); }
    printf("  esp-flash round-trip ok (10 records)\n");

    /* AND A BUFFER TOO NARROW FOR A RECORD IS AN ERROR, NOT A SHORTER RECORD (2026-12-04). This
     * backend capped the copy, advanced past the whole record and returned the truncated length, so
     * a caller with a buffer under BLACKBOX_LINE_MAX put records with their tails missing on the
     * air and nothing said so. Found in the project that uses this backend on a radio node, where
     * the frames are narrower than a record. The walk must still make progress, which is the
     * second assertion. */
    { size_t cur = 0; char tiny[8]; int cut = 0, whole = 0;
      for (;;) {
          const int r = blackbox_pull(&h, &cur, tiny, sizeof tiny);
          if (r == 0) break;
          if (r == BLACKBOX_PULL_TOOLONG) cut++; else whole++;
      }
      assert(cut == 10 && whole == 0); }
    printf("  esp-flash pull-toolong ok (10 cut, none mistaken for a whole record)\n");

    /* circular wrap + eviction: push far past capacity; expect a bounded, most-recent window */
    blackbox_clear(&h);
    const int N = 2000;
    for (int i = 0; i < N; i++) {
        evt_t e = { 7, (uint16_t)i };
        assert(blackbox_insert(&h, &cfg_evt, &e) == 0);
        if ((i % 50) == 0) assert(blackbox_flush(&h) == 0);
    }
    assert(blackbox_flush(&h) == 0);
    blackbox_status(&h, &st);
    assert(st.count > 0 && st.count < (uint32_t)N);        /* older records evicted → bounded */
    uint32_t kept = st.count;
    { size_t cur = 0; char line[BLACKBOX_LINE_MAX]; int prev = -1, k = 0, first = -1, last = -1;
      while (blackbox_pull(&h, &cur, line, sizeof line) > 0) {
          int ix = line_idx(line);
          if (first < 0) first = ix;
          if (prev >= 0) assert(ix == prev + 1);           /* strictly contiguous (FIFO by append) */
          prev = ix; last = ix; k++;
      }
      assert(k == (int)kept);
      assert(last == N - 1);                                /* the newest record survives */
      assert(first == N - (int)kept);                       /* survivors are the most-recent window */
      printf("  esp-flash wrap ok (kept %d of %d, idx %d..%d)\n", k, N, first, last);
    }

    /* reboot: flush, drop the RAM pool, re-init over the same (persistent) partition → recover */
    blackbox_deinit(&h);
    memset(pool, 0, sizeof pool);                           /* simulate RAM loss across a reboot */
    blackbox_handle_t h2;
    assert(blackbox_init(&h2, &cfg) == 0);                  /* recovery scan of the flash log */
    blackbox_status(&h2, &st);
    assert(st.count == kept);                               /* recovered count matches the in-session window */
    { size_t cur = 0; char line[BLACKBOX_LINE_MAX]; int k = 0, last = -1;
      while (blackbox_pull(&h2, &cur, line, sizeof line) > 0) { last = line_idx(line); k++; }
      assert(k == (int)kept && last == N - 1); }
    printf("  esp-flash recovery ok (recovered %u records after reboot)\n", kept);

    blackbox_clear(&h2);
    blackbox_status(&h2, &st);
    assert(st.count == 0 && st.corruptions == 0);

    /* THE RECORD CAP, AND THE ONE THING IT MUST NOT DO (2026-12-08).
     *
     * `max_records` reached this backend from config, was printed in the owner's status line as
     * `bound=`, and was then ignored: the only bound here was the PARTITION, which on the project
     * that uses it meant 15000 records and climbing. The cap drops whole oldest SECTORS, so the
     * count settles BELOW the cap rather than exactly on it -- a sector is the smallest unit NOR
     * can erase, and trimming to the record would cost an erase cycle per record. */
    /* THE RECORD CAP, AND THE ONE THING IT MUST NOT DO (2026-12-08).
     *
     * `max_records` reached this backend from config, was printed in the owner's status line as
     * `bound=`, and was then ignored: the only bound here was the PARTITION, which on the project
     * that uses it meant 15000 records and climbing.
     *
     * SELF-CALIBRATING, because every figure below depends on how many records fit a sector, and
     * that depends on the record's width -- which grows with the index in its own payload. A cap
     * guessed from one record's length came out at the whole partition and made this test assert
     * nonsense. So: fill it unbounded first, see what the partition actually holds, and size the
     * cap from THAT. */
    uint32_t partition_records = 0;
    { blackbox_bound(&h2, 0u, 0u);
      for (int i = 0; i < 4000; i++) { evt_t e = { (uint8_t)i, (uint16_t)i }; assert(blackbox_insert(&h2, &cfg_evt, &e) == 0); assert(blackbox_flush(&h2) == 0); }
      blackbox_status(&h2, &st);
      partition_records = st.count; }
    assert(partition_records > 8u);
    /* HALF, so the cap sits comfortably ABOVE one sector's worth -- the normal regime. A cap
       BELOW one sector is legal and documented (it keeps one sector) but it makes every figure here
       degenerate: an earlier version of this test "trimmed to 1 record" and called that a pass. */
    const uint32_t cap = partition_records / 2u;

    blackbox_bound(&h2, cap, 0u);
    for (uint32_t i = 0; i < partition_records; i++) { evt_t e = { (uint8_t)i, (uint16_t)i }; assert(blackbox_insert(&h2, &cfg_evt, &e) == 0); assert(blackbox_flush(&h2) == 0); }
    blackbox_status(&h2, &st);
    assert(st.count > 0u);                         /* it did not empty the store */
    assert(st.count < partition_records);          /* and it bounds BELOW what the partition holds */
    assert(st.max_records == cap);                 /* and it is reported, as it always was */
    printf("  esp-flash cap ok (%u records under a cap of %u; the partition holds %u)\n", (unsigned)st.count, (unsigned)cap, (unsigned)partition_records);

    /* AND THE COUNT STILL MEANS WHAT IT SAYS. The wrap path has always kept `count` equal to what a
       walk can actually read (the wrap case above asserts exactly that), so a cap that evicts by a
       different route has to preserve the same invariant -- otherwise `bb stat` reports a store
       that is not there, and every consumer of the count is reading fiction. */
    { size_t cur = 0; char line[BLACKBOX_LINE_MAX]; uint32_t k = 0;
      while (blackbox_pull(&h2, &cur, line, sizeof line) > 0) k++;
      assert(k == st.count); }
    printf("  esp-flash cap keeps count == readable\n");

    /* AND THE TRUNCATION HAZARD THE CAP CREATES, PINNED AS A KNOWN CONDITIONAL RISK rather than as
     * a bug: there is no guard against it in the library, deliberately (see the note beside
     * blackbox_bound). A walk starts at the OLDEST record and the cap evicts the oldest, so an
     * owner that writes faster than it reads can have eviction overtake its own cursor -- and the
     * walk's termination test ("the next sector is the oldest, so I have been round") is satisfied
     * by an evicted cursor, so it looks like a clean end.
     *
     * THIS ASSERTS THE SHAPE OF THE RISK, NOT A GUARD: writing hard under a walk makes it end
     * early, and that is the documented consequence of choosing a cap. An owner who cares must
     * notice the walk was SHORT -- fewer records than the store held -- which is what iotdata's
     * node layer reports ("short: the store lost records while it was read"). If this assertion
     * ever starts failing because the walk completes, the library has grown a guard and this
     * comment is what should be re-read.
     *
     * The reason it is not guarded: measured on the node this backend was written for, a dump reads
     * ~4 records a frame and writes ~2.3, so the cursor gains and finishes. A hold would suspend
     * the bound for the length of the walk -- 45 minutes for 4000 records, during which the store
     * grew 42% past its ceiling -- to prevent something that was never observed. */
    { const uint32_t at_cap = st.count;
      size_t cur = 0; char line[BLACKBOX_LINE_MAX]; uint32_t walked = 0;
      while (blackbox_pull(&h2, &cur, line, sizeof line) > 0) {
          walked++;
          /* write HARD under the walk: several records per record read, so eviction wins the race */
          for (int w = 0; w < 4; w++) { evt_t e = { 7u, 7u }; assert(blackbox_insert(&h2, &cfg_evt, &e) == 0); }
          assert(blackbox_flush(&h2) == 0);
          if (walked > partition_records * 2u) break;   /* a walk that will not end is a different bug */
      }
      assert(walked < at_cap);                          /* the documented consequence, not a guard */
      printf("  esp-flash cap truncates a walk that writes faster than it reads (%u of %u) -- known, unguarded\n",
             (unsigned)walked, (unsigned)at_cap);
    }

    blackbox_deinit(&h2);
    printf("  OK\n");
    return 0;
}
