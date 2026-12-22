/* test_blackbox — exercises the API against whichever PERSIST backend it is compiled with.
 * Build via the Makefile (`make test`), which runs it once for PERSIST_NONE and once for PERSIST_FILE.
 * SPDX-License-Identifier: CC-BY-NC-SA-4.0 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

int test_clock(char *o, size_t n);   /* the BLACKBOX_CLOCK hook (defined below, named via -D) */
#include "blackbox.h"

int test_clock(char *o, size_t n) { static unsigned seq = 1000; return snprintf(o, n, "%u:%u", seq++, 7u); }

typedef struct { uint8_t reason; uint16_t bootcount; } evt_t;
static int enc_evt(const blackbox_struct_config_t *sc, const void *d, char *o, size_t n) {
    (void)sc; const evt_t *e = (const evt_t *)d; return snprintf(o, n, "%u,%u", e->reason, e->bootcount);
}
/* NOT critical: these suites stage records and flush them deliberately, which is the whole
   point of the batching and panic cases below -- a critical type would flush on every insert. */
static const blackbox_struct_config_t cfg_evt = { "LC", enc_evt, NULL, false };

#if BLACKBOX_PERSIST == 1
/* line = "LC,<clock>,<reason>,<bootcount>": the bootcount is the field after the third comma (the clock holds none). */
static int line_idx(const char *line) {
    int c = 0;
    for (const char *p = line; *p; p++)
        if (*p == ',' && ++c == 3) return atoi(p + 1);
    return -1;
}
/* A WALK OF THE WHOLE STORE: how many records, the bytes they are (each with its newline), the first and the last bootcount,
   and whether each was one more than the one before it. */
typedef struct { uint32_t records, bytes; int first, last; bool run; } walked_t;
static walked_t walk_all(blackbox_handle_t *h) {
    walked_t w = { 0u, 0u, -1, -1, true };
    size_t cur = 0;
    char line[BLACKBOX_LINE_MAX];
    int r;
    while ((r = blackbox_pull(h, &cur, line, sizeof line)) > 0) {
        const int ix = line_idx(line);
        if (w.last >= 0 && ix != w.last + 1) w.run = false;
        if (w.first < 0) w.first = ix;
        w.last = ix;
        w.records++;
        w.bytes += (uint32_t)r + 1u;
    }
    return w;
}
#endif

int main(void) {
    static char pool[512];
    blackbox_config_t cfg = {
        .pool = pool, .pool_sz = sizeof pool, .flush = BLACKBOX_FLUSH_MANUAL,
        .persist_arg = "/tmp/bb_test.csv", .enabled = true,
    };
    blackbox_handle_t h;
    assert(blackbox_init(&h, &cfg) == 0);
    blackbox_clear(&h);

    for (int i = 0; i < 5; i++) {
        evt_t e = { (uint8_t)i, (uint16_t)(100 + i) };
        assert(blackbox_insert(&h, &cfg_evt, &e) == 0);
    }
    assert(blackbox_flush(&h) == 0);

    blackbox_status_t st;
    blackbox_status(&h, &st);
    char sbuf[192];
    blackbox_status_str(&st, BLACKBOX_STATUS_ALL, sbuf, sizeof sbuf);
    printf("  %s\n", sbuf);
    assert(st.count == 5 && st.inserted == 5);

    size_t cur = 0; char line[BLACKBOX_LINE_MAX]; int nrec = 0;
    while (blackbox_pull(&h, &cur, line, sizeof line) > 0) { printf("    %s\n", line); nrec++; }
    assert(nrec == 5);

    /* tag filter (integer-packed matching) */
    evt_t ef = { 7, 7 };
    blackbox_clear(&h);
    blackbox_filter_mode(&h, BLACKBOX_FILTER_EXCLUDE);
    assert(blackbox_filter_add(&h, "LC") == 0);
    (void)blackbox_insert(&h, &cfg_evt, &ef);              /* LC excluded → filtered */
    blackbox_status(&h, &st);
    assert(st.count == 0 && st.filtered >= 1 && st.filter_mode == BLACKBOX_FILTER_EXCLUDE && st.filter_count == 1);
    blackbox_filter_clear(&h);
    blackbox_filter_mode(&h, BLACKBOX_FILTER_INCLUDE);
    blackbox_filter_add(&h, "XX");
    (void)blackbox_insert(&h, &cfg_evt, &ef);              /* LC not in include list → filtered */
    blackbox_status(&h, &st);
    assert(st.count == 0);
    blackbox_filter_add(&h, "LC");
    (void)blackbox_insert(&h, &cfg_evt, &ef);              /* LC now included → recorded */
    blackbox_status(&h, &st);
    assert(st.count == 1);
    printf("  filter ok (filtered=%u, tag_bytes=%zu)\n", st.filtered, sizeof(blackbox_tag_t));

    /* CLEAR EMPTIES THE LIST AND LEAVES THE MODE (2026-12-07). It used to set the mode OFF as well,
       so the obvious swap-one-filter-for-another -- mode(INCLUDE), clear, add -- recorded EVERYTHING
       instead of only the new tag. The two assertions below are the two halves of the new contract:
       the mode survives the clear, and an EMPTY list records everything whatever the mode says,
       because "include none of it" would stop the recorder dead and a recorder that stops silently
       is the one failure you find out about when you need the records. */
    blackbox_filter_mode(&h, BLACKBOX_FILTER_INCLUDE);
    blackbox_filter_add(&h, "LC");
    blackbox_filter_clear(&h);
    blackbox_status(&h, &st);
    assert(st.filter_mode == BLACKBOX_FILTER_INCLUDE);     /* the mode SURVIVED the clear */
    assert(st.filter_count == 0);                          /* and the list did not */
    blackbox_clear(&h);
    (void)blackbox_insert(&h, &cfg_evt, &ef);              /* include-with-nothing-listed: no intent */
    blackbox_status(&h, &st);
    assert(st.count == 1);                                 /* ... so it records, and does not go dark */
    blackbox_filter_add(&h, "XX");                         /* and the moment a tag lands, it bites */
    (void)blackbox_insert(&h, &cfg_evt, &ef);
    blackbox_status(&h, &st);
    assert(st.count == 1);                                 /* LC is not XX: filtered, as asked */
    printf("  filter clear ok (mode survives, empty list records, first tag bites)\n");

    blackbox_filter_mode(&h, BLACKBOX_FILTER_OFF);
    blackbox_filter_clear(&h);
    blackbox_clear(&h);

    /* runtime bound: NONE evicts to max_records; FILE rotates the file by max_bytes */
    blackbox_bound(&h, 2, 0);
    for (int i = 0; i < 4; i++) { evt_t eb = { (uint8_t)i, 0 }; (void)blackbox_insert(&h, &cfg_evt, &eb); }
    blackbox_status(&h, &st);
    assert(st.max_records == 2);
#if BLACKBOX_PERSIST != 1                                 /* NONE ring */
    assert(st.count == 2);                                /* only the 2 newest kept */
    printf("  bound ok (NONE kept %u of 4)\n", st.count);
#else                                                     /* FILE — whole files: the active one and those behind it */
    /* THE FILE STORE IS PIECES (2026-12-22, iotdata I.88 (6)): a bound is cut into generations + 1 of them, and every file is
       the store. They were BACKUPS until then, which no walk read, so a turn left the store all but empty; and max_records was
       not applied at all. The records here are fourteen to sixteen bytes. */
    {   /* THE BYTES: 240 in four pieces of 60, three records to a file; a walk reads every file, oldest first */
        blackbox_config_t gcfg = cfg; gcfg.generations = 3; gcfg.max_bytes = 240;
        blackbox_handle_t gh; assert(blackbox_init(&gh, &gcfg) == 0); blackbox_clear(&gh);
        for (int i = 0; i < 40; i++) {
            evt_t eb = { (uint8_t)i, (uint16_t)i };
            assert(blackbox_insert(&gh, &cfg_evt, &eb) == 0 && blackbox_flush(&gh) == 0);
            blackbox_status(&gh, &st);
            assert(st.bytes <= 240u);                        /* never above the bound, after any write */
        }
        const walked_t w = walk_all(&gh);
        assert(w.records == st.count && w.bytes == st.bytes); /* what it says is what a walk reads, every file of it */
        assert(w.run && w.last == 39 && st.count >= 10u);     /* the newest, a run back from it, and three files' worth behind */
        { FILE *f3 = fopen("/tmp/bb_test.csv.3", "r"); assert(f3); (void)fclose(f3);
          FILE *f4 = fopen("/tmp/bb_test.csv.4", "r"); assert(f4 == NULL); }   /* three behind it, and no more */
        printf("  bound ok (FILE bytes: the newest %u records, %u of 240 bytes, every file read)\n", st.count, st.bytes);
        blackbox_clear(&gh);
        { FILE *f1 = fopen("/tmp/bb_test.csv.1", "r"); assert(f1 == NULL); }   /* a clear is every file: every file is the store */
        blackbox_deinit(&gh);
    }
    {   /* THE RECORDS, which no file store applied until then: ten, in four pieces of two */
        blackbox_config_t rcfg = cfg; rcfg.generations = 3; rcfg.max_records = 10;
        blackbox_handle_t rh; assert(blackbox_init(&rh, &rcfg) == 0); blackbox_clear(&rh);
        for (int i = 0; i < 40; i++) {
            evt_t eb = { 1u, (uint16_t)i };
            assert(blackbox_insert(&rh, &cfg_evt, &eb) == 0 && blackbox_flush(&rh) == 0);
            blackbox_status(&rh, &st);
            assert(st.count <= 10u);
        }
        walked_t w = walk_all(&rh);
        assert(w.records == st.count && w.run && w.last == 39 && st.count >= 7u);   /* three files of two behind, and the newest */
        printf("  bound ok (FILE records: the newest %u of 40, at most 10)\n", st.count);

        /* A BOUND LOWERED IS APPLIED WHEN IT IS SET: the oldest files go at once, down to the active one */
        blackbox_bound(&rh, 3u, 0u);
        blackbox_status(&rh, &st);
        w = walk_all(&rh);
        assert(st.count <= 3u && w.records == st.count && w.last == 39);
        printf("  bound lowered ok (FILE: %u left, the newest)\n", st.count);

        /* A PLACE KEPT FROM BEFORE ITS FILE WENT goes on from the oldest there is -- what was next after it -- and not from
           wherever its bytes now fall */
        blackbox_bound(&rh, 10u, 0u);
        for (int i = 40; i < 50; i++) { evt_t eb = { 1u, (uint16_t)i }; assert(blackbox_insert(&rh, &cfg_evt, &eb) == 0 && blackbox_flush(&rh) == 0); }
        size_t place = 0;
        char rec[BLACKBOX_LINE_MAX];
        assert(blackbox_pull(&rh, &place, rec, sizeof rec) > 0);
        const int had = line_idx(rec);                        /* the oldest, in the oldest file */
        for (int i = 50; i < 60; i++) { evt_t eb = { 1u, (uint16_t)i }; assert(blackbox_insert(&rh, &cfg_evt, &eb) == 0 && blackbox_flush(&rh) == 0); }
        assert(blackbox_pull(&rh, &place, rec, sizeof rec) > 0);
        const int got = line_idx(rec);
        w = walk_all(&rh);
        assert(got == w.first && got > had + 1);              /* the oldest there is now, and nothing older */
        printf("  place kept ok (FILE: read %d, its file went, went on at %d)\n", had, got);

        /* AND A START FINDS EVERY FILE, as the store it is */
        blackbox_status(&rh, &st);
        const uint32_t count = st.count, bytes = st.bytes;
        blackbox_deinit(&rh);
        assert(blackbox_init(&rh, &rcfg) == 0);
        blackbox_status(&rh, &st);
        w = walk_all(&rh);
        assert(st.count == count && st.bytes == bytes && w.records == count && w.bytes == bytes && w.run && w.last == 59);
        printf("  started again ok (FILE: %u records found in its files)\n", count);
        blackbox_clear(&rh);
        blackbox_deinit(&rh);
    }
    {   /* NO FILE BEHIND IT (generations 0): one piece, the file emptied before the write that would pass a bound, as it always was */
        blackbox_config_t ocfg = cfg; ocfg.generations = 0; ocfg.max_bytes = 60;
        blackbox_handle_t oh; assert(blackbox_init(&oh, &ocfg) == 0); blackbox_clear(&oh);
        for (int i = 0; i < 40; i++) {
            evt_t eb = { (uint8_t)i, (uint16_t)i };
            assert(blackbox_insert(&oh, &cfg_evt, &eb) == 0 && blackbox_flush(&oh) == 0);
            blackbox_status(&oh, &st);
            assert(st.bytes <= 60u && st.count >= 1u);
        }
        { FILE *nf = fopen("/tmp/bb_test.csv.1", "r"); assert(nf == NULL); }   /* overwrite: nothing behind it */
        blackbox_bound(&oh, 3u, 0u);                          /* and the records the same way */
        for (int i = 40; i < 50; i++) {
            evt_t eb = { 1u, (uint16_t)i };
            assert(blackbox_insert(&oh, &cfg_evt, &eb) == 0 && blackbox_flush(&oh) == 0);
            blackbox_status(&oh, &st);
            assert(st.count >= 1u && st.count <= 3u);
        }
        printf("  bound ok (FILE generations=0: overwrite, bytes and records alike)\n");
        blackbox_clear(&oh);
        blackbox_deinit(&oh);
    }
#endif
    blackbox_bound(&h, 0, 0);
    blackbox_clear(&h);

    blackbox_enable(&h, false);
    evt_t e2 = { 9, 999 };
    (void)blackbox_insert(&h, &cfg_evt, &e2);
    blackbox_status(&h, &st);
    assert(st.dropped >= 1);
    printf("  disabled-drop ok (dropped=%u)\n", st.dropped);

    blackbox_clear(&h);
    blackbox_status(&h, &st);
    assert(st.count == 0);

    /* A RECORD THAT DOES NOT FIT THE CALLER'S BUFFER SAYS SO (BLACKBOX_PULL_TOOLONG, 2026-12-04).
     * It used to return the truncated length like any other success, and a truncated CSV line still
     * parses -- one field short, or one byte short of a hex frame -- so a caller with a buffer
     * narrower than BLACKBOX_LINE_MAX published records with their tails missing and nothing said
     * anything. Both properties matter: the REPORT, and that the cursor still advances past the
     * whole record so a walk continues with the next one instead of re-reading a tail as a record
     * of its own. Asserted against whichever backend this build is, since each truncates its own
     * way (fgets splits the line; the flash backend caps the copy). */
    {
        blackbox_enable(&h, true);               /* the group above left it off */
        blackbox_clear(&h);
        for (int i = 0; i < 3; i++) { evt_t e = { (uint8_t)(i + 1), (uint16_t)(700 + i) }; assert(blackbox_insert(&h, &cfg_evt, &e) == 0); }
        assert(blackbox_flush(&h) == 0);
        size_t c = 0;
        char full[BLACKBOX_LINE_MAX];
        int whole = 0;
        while (blackbox_pull(&h, &c, full, sizeof full) > 0) whole++;
        assert(whole == 3);                      /* a buffer the module's own size reads them all */

        char tiny[8];                            /* every record is longer than this */
        size_t t = 0;
        int cut = 0, other = 0;
        for (;;) {
            const int r = blackbox_pull(&h, &t, tiny, sizeof tiny);
            if (r == 0) break;
            if (r == BLACKBOX_PULL_TOOLONG) { cut++; assert(strlen(tiny) <= sizeof(tiny) - 1); }
            else { other++; }
        }
        assert(cut == 3);                        /* three records, three refusals ... */
        assert(other == 0);                      /* ... and not one tail mistaken for a record */
        printf("  pull-toolong ok (%d record(s) reported as cut, none split in two)\n", cut);
        blackbox_clear(&h);
    }

#if BLACKBOX_PERSIST == 1
    /* A RECORDER THAT STARTS ON A FILE THAT IS THERE ALREADY, which every restart of a host process is. What the file holds
     * counts from the start, so a reader that walks as many records as `count` says has all of them, the newest included,
     * and the byte bound is one on the file and not on what this run adds to it. Each start here has a pool of its own, as a
     * new process has. */
    {
        static char pools[5][512];
        const char *const path = "/tmp/bb_test_again.csv";
        remove(path); remove("/tmp/bb_test_again.csv.1");
        blackbox_config_t c1 = cfg; c1.persist_arg = path; c1.pool = pools[0];
        blackbox_handle_t r;
        assert(blackbox_init(&r, &c1) == 0);
        blackbox_status(&r, &st);
        assert(st.count == 0 && st.bytes == 0);              /* no file yet, and nothing is made up */
        { FILE *f = fopen(path, "r"); assert(f == NULL); }   /* nor is one made by looking */
        for (int i = 0; i < 5; i++) { evt_t e = { (uint8_t)i, (uint16_t)(100 + i) }; assert(blackbox_insert(&r, &cfg_evt, &e) == 0); }
        assert(blackbox_flush(&r) == 0);
        blackbox_deinit(&r);

        blackbox_config_t c2 = c1; c2.pool = pools[1];
        assert(blackbox_init(&r, &c2) == 0);
        blackbox_status(&r, &st);
        long size = 0;
        { FILE *f = fopen(path, "r"); assert(f && fseek(f, 0, SEEK_END) == 0); size = ftell(f); (void)fclose(f); }
        assert(st.count == 5 && (long)st.bytes == size);     /* the five, and what the file is long */
        assert(st.inserted == 0 && st.adopted == 0);         /* none of them this run's, and no pool survived */
        for (int i = 0; i < 2; i++) { evt_t e = { 9, (uint16_t)(200 + i) }; assert(blackbox_insert(&r, &cfg_evt, &e) == 0); }
        blackbox_status(&r, &st);
        assert(st.count == 7 && st.inserted == 2);
        size_t c = 0;
        char rec[BLACKBOX_LINE_MAX] = "";
        for (uint32_t i = 0; i < st.count; i++) assert(blackbox_pull(&r, &c, rec, sizeof rec) > 0);
        assert(strstr(rec, ",9,201") != NULL);               /* as many as it says, and the last is the newest */
        assert(blackbox_pull(&r, &c, rec, sizeof rec) == 0); /* and there are no more */

        /* STAGED AND NOT YET WRITTEN, in a pool that survives: those count as well, and once */
        { evt_t e = { 9, 300 }; assert(blackbox_insert(&r, &cfg_evt, &e) == 0); }
        blackbox_deinit(&r);
        assert(blackbox_init(&r, &c2) == 0);
        blackbox_status(&r, &st);
        assert(st.count == 8 && st.adopted == 1);
        assert(blackbox_flush(&r) == 0);
        blackbox_status(&r, &st);
        assert(st.count == 8);
        blackbox_deinit(&r);

        /* THE BOUND, ON THE FILES TOGETHER (2026-12-22): eight records are there, and the file that holds them is already past
           its share -- the bound in two pieces, with one file behind the active one -- so the first write turns it over. It is
           not lost: the file behind is the store too, as it was not until then. It goes, whole, when the bound is passed. */
        long eight = 0;                                      /* the file as it is now, not as it was at five */
        { FILE *f = fopen(path, "r"); assert(f && fseek(f, 0, SEEK_END) == 0); eight = ftell(f); (void)fclose(f); }
        blackbox_config_t c3 = c1; c3.pool = pools[2]; c3.max_bytes = (uint32_t)eight + 60u; c3.generations = 1;
        assert(blackbox_init(&r, &c3) == 0);
        { evt_t e = { 8, 400 }; assert(blackbox_insert(&r, &cfg_evt, &e) == 0 && blackbox_flush(&r) == 0); }
        { FILE *f = fopen("/tmp/bb_test_again.csv.1", "r"); assert(f != NULL); (void)fclose(f); }   /* what was there counted */
        blackbox_status(&r, &st);
        assert(st.count == 9u);                              /* and is there to be read: the eight, and the new one */
        { const walked_t w = walk_all(&r); assert(w.records == 9u && w.bytes == st.bytes && w.last == 400); }
        uint32_t k = 1u;
        while (k < 40u && st.count > k) {                    /* until the eight go */
            evt_t e = { 8, (uint16_t)(400u + k) };
            assert(blackbox_insert(&r, &cfg_evt, &e) == 0 && blackbox_flush(&r) == 0);
            k++;
            blackbox_status(&r, &st);
            assert(st.bytes <= c3.max_bytes);
        }
        assert(st.count == k && k > 1u);                     /* together, as their file went, and not before a write passed the bound */
        { FILE *f = fopen("/tmp/bb_test_again.csv.1", "r"); assert(f == NULL); }
        blackbox_deinit(&r);

        /* A LINE THAT WAS NEVER FINISHED, as a cut of the power leaves one: no record, until something ends it */
        { FILE *f = fopen(path, "w"); assert(f); (void)fputs("LC,1:7,1,1\nLC,2:7,2", f); (void)fclose(f); }
        blackbox_config_t c4 = c1; c4.pool = pools[3];
        assert(blackbox_init(&r, &c4) == 0);
        blackbox_status(&r, &st);
        assert(st.count == 1 && st.bytes == 19u);
        blackbox_deinit(&r);

        /* AN EMPTY FILE, and one that is longer than the piece it is read in */
        { FILE *f = fopen(path, "w"); assert(f); (void)fclose(f); }
        assert(blackbox_init(&r, &c4) == 0);
        blackbox_status(&r, &st);
        assert(st.count == 0 && st.bytes == 0);
        blackbox_deinit(&r);
        { FILE *f = fopen(path, "w"); assert(f); for (int i = 0; i < 1000; i++) (void)fprintf(f, "LC,%d:7,1,1\n", i); (void)fclose(f); }
        blackbox_config_t c5 = c1; c5.pool = pools[4];
        assert(blackbox_init(&r, &c5) == 0);
        blackbox_status(&r, &st);
        assert(st.count == 1000);
        blackbox_deinit(&r);
        remove(path); remove("/tmp/bb_test_again.csv.1");
        printf("  started again ok (what the file holds is counted, walked to the newest, and bounded)\n");
    }
#endif

    /* default (enabled=false) must record nothing */
    blackbox_config_t cfg2 = cfg; cfg2.enabled = false;
    blackbox_handle_t h2;
    assert(blackbox_init(&h2, &cfg2) == 0);
    blackbox_clear(&h2);
    evt_t e3 = { 1, 2 };
    (void)blackbox_insert(&h2, &cfg_evt, &e3);
    blackbox_status_t st2;
    blackbox_status(&h2, &st2);
    assert(st2.count == 0 && st2.dropped >= 1);
    printf("  default-disabled ok\n");
    blackbox_deinit(&h2);

    /* pool guard-band canaries: taint detection + (NONE) survivable adoption over the same buffer */
    {
        static char cpool[256];
        blackbox_config_t ccfg = cfg;
        ccfg.pool = cpool; ccfg.pool_sz = sizeof cpool; ccfg.enabled = true;
        blackbox_handle_t ch;
        assert(blackbox_init(&ch, &ccfg) == 0);
        blackbox_clear(&ch);
        for (int i = 0; i < 3; i++) { evt_t e = { (uint8_t)i, (uint16_t)i }; assert(blackbox_insert(&ch, &cfg_evt, &e) == 0); }
        blackbox_status(&ch, &st);
        assert(st.count == 3 && st.corruptions == 0);

        ((unsigned char *)cpool)[sizeof(cpool) - 1] ^= 0xFFu;   /* trample the back guard band */
        assert(blackbox_validate(&ch) == false);           /* validate must catch it, reset, count it */
        blackbox_status(&ch, &st);
        assert(st.corruptions == 1 && st.count == 0);
        assert(blackbox_validate(&ch) == true);            /* re-stamped → clean again */
        printf("  canary taint ok (corruptions=%u, reset to count=%u)\n", st.corruptions, st.count);

#if BLACKBOX_PERSIST != 1                                   /* NONE keeps records in the pool itself */
        for (int i = 0; i < 4; i++) { evt_t e = { (uint8_t)i, (uint16_t)i }; assert(blackbox_insert(&ch, &cfg_evt, &e) == 0); }
        blackbox_handle_t ch2;
        assert(blackbox_init(&ch2, &ccfg) == 0);            /* re-init over the SAME buffer (as RTC survives a reboot) — no clear */
        blackbox_status(&ch2, &st);
        assert(st.count == 4);                              /* intact canaries → adopt, don't start fresh */
        printf("  canary adopt ok (recovered %u records from surviving pool)\n", st.count);
        blackbox_deinit(&ch2);
#endif
        blackbox_deinit(&ch);
    }

    blackbox_deinit(&h);
    printf("  OK\n");
    return 0;
}
