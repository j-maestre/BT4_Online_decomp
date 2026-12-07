/* ------------------------------------------------------------------------------------------------ online resync
 * (Included by gs/net.c, after roll_tick's helpers.) When the two copies' check values differ (sync_check), each
 * copy goes on with its own fight: the other player's buttons drive a fighter that is somewhere else on this
 * screen, and it plays like the CPU. This puts the two back together without ending the match.
 *
 * The host proposes a blank RS_LEAD blanks ahead (T_RS_PROPOSE, with a number for where the game's state lies in its
 * memory: Port_ResyncLayout); the joining side agrees when its own number is the same (T_RS_ANSWER). At that blank
 * both wait until every input before it is known (nothing is left to run again), and there:
 *   - the joining side sends a checksum of every 4 KB page of the game's state (its variables, its heap and the
 *     scratchpad: Port_ResyncRegion; the port's variables that are this machine's own, Port_ResyncKeep, count as
 *     zeros),
 *   - the host answers with its own pages where the checksums differ, compressed (miniz), and a checksum of all of
 *     its pages,
 *   - the joining side puts them in place (keeping its own port variables), checks the result against the host's
 *     checksum, forgets its rollback saves (they lead to the old state), and both go on from that blank.
 * The stack, the port's own blocks and everything of the port outside the state stay as they are on each side.
 * Both transfers go in T_RS_CHUNK packets that the receiver acknowledges by bitmap (T_RS_ACK), resent until they
 * arrive. A proposal that gets no answer (a copy without this, or another layout) changes nothing: the match goes
 * on as before. The check values of the blanks before the resync are not compared again. */
#include "../../third_party/miniz/miniz.h"

enum { T_RS_PROPOSE = 60, T_RS_ANSWER = 61, T_RS_CHUNK = 62, T_RS_ACK = 63, T_RS_CANCEL = 64 };
enum { RS_CHUNK = 1100, RS_ACK_WORDS = 32, RS_LEAD = 40, RS_TRIES = 6, RS_PAGE = 4096, RS_HEAD = 28,
       RS_KIND_HASHES = 1, RS_KIND_PAGES = 2, RS_MARK = 0x31535952 /* "RYS1" */ };
enum { RS_NONE, RS_PROPOSED, RS_AGREED };

extern int Port_ResyncRegions(void);
extern uint8_t *Port_ResyncRegion(int i, size_t *n);
extern int Port_ResyncKeeps(void);
extern uint8_t *Port_ResyncKeep(int i, size_t *n);
extern uint64_t Port_ResyncLayout(void);
extern void Port_RollForget(void);

static int sRsState;
static uint32_t sRsAt;          /* the blank agreed or proposed (0: none) */
static uint32_t sRsIgnore;      /* check values of blanks up to this one are from before a resync */
static uint32_t sRsNext;        /* host: no proposal before this blank */
static int sRsTries, sRsOk, sRsCancelled;
static uint32_t sRsCancelAt;    /* host: the blank of the last proposal it withdrew (told again when asked) */
static uint32_t sRsNow;         /* the blank roll_tick is at */

typedef struct {
    uint32_t at, kind, total, chunks, got;
    int done, dirty;
    uint8_t *buf, *have;
    uint64_t ackNs, lastNs;
} RsRx;
static RsRx sRsRx;

typedef struct {
    uint32_t at, kind, total, chunks, left;
    const uint8_t *buf;
    uint8_t *acked;
    uint64_t *sent;
    uint64_t progressNs;
} RsTx;
static RsTx sRsTx;

static int rs_testing(void) { return getenv("BT3_TEST_RESYNC_LOG") != NULL; }

static void rs_reset(void) {
    free(sRsRx.buf);
    free(sRsRx.have);
    memset(&sRsRx, 0, sizeof(sRsRx));
    memset(&sRsTx, 0, sizeof(sRsTx));
    sRsState = RS_NONE;
    sRsAt = sRsIgnore = sRsNext = sRsCancelAt = sRsNow = 0;
    sRsTries = sRsOk = sRsCancelled = 0;
}

static void rs_send(const void *buf, int n) {
    if (sLoss != 0 && (rand() % 100) < sLoss) { /* (the test line's losses, as send_to_peer) */
        return;
    }
    net_send(buf, n, &sPeer);
}

static void rs_propose_send(void) {
    uint64_t layout = Port_ResyncLayout();
    uint32_t p[6] = {MAGIC, T_RS_PROPOSE, sRsAt, (uint32_t)layout, (uint32_t)(layout >> 32), (uint32_t)sRsTries};
    rs_send(p, (int)sizeof(p));
}

static void rs_cancel_send(uint32_t at) {
    uint32_t p[3] = {MAGIC, T_RS_CANCEL, at};
    rs_send(p, (int)sizeof(p));
}

/* sync_check: the notes of blank `was` differ. The host proposes a resync (at most RS_TRIES a session, one at a
   time, not again for a while after one). Returns 1 when a resync is under way or proposed. */
static int rs_apart(uint32_t was, unsigned tick) {
    (void)was;
    if (sRsState != RS_NONE) {
        return 1;
    }
    if (sMode != 1 || desync_ends() || Port_ResyncLayout() == 0 || getenv("BT3_NET_NO_RESYNC") != NULL) {
        return 0;
    }
    if (sRsTries >= RS_TRIES || tick < sRsNext) {
        return sRsTries < RS_TRIES;
    }
    sRsTries++;
    sRsAt = (uint32_t)tick + (getenv("BT3_TEST_RESYNC_LEAD") != NULL ? (uint32_t)atoi(getenv("BT3_TEST_RESYNC_LEAD")) : RS_LEAD);
    /* (testing: BT3_TEST_RESYNC_LEAD=<blanks> lets the two fights go apart for longer first) */
    sRsState = RS_PROPOSED;
    sRsCancelled = 0;
    fprintf(stderr, "bt3: net: resync: proposed for blank %u (attempt %d)\n", (unsigned)sRsAt, sRsTries);
    rs_propose_send();
    return 1;
}

/* roll_tick, every new blank (not one run again): proposals said again, one that came too late withdrawn. */
static void rs_tick(unsigned tick) {
    sRsNow = (uint32_t)tick;
    if (sMode == 1 && sRsState == RS_PROPOSED) {
        if ((uint32_t)tick + 10 >= sRsAt) { /* no answer in time: withdrawn (the other side, if it did agree, is told) */
            fprintf(stderr, "bt3: net: resync: no answer for blank %u: withdrawn\n", (unsigned)sRsAt);
            sRsCancelAt = sRsAt;
            rs_cancel_send(sRsAt);
            sRsState = RS_NONE;
            sRsAt = 0;
            sRsNext = (uint32_t)tick + 600;
        } else if (tick % 4 == 0) {
            rs_propose_send();
        }
    }
}

static void rs_ack_send(void) {
    uint32_t p[5 + RS_ACK_WORDS], base = 0, i;
    if (sRsRx.chunks == 0) {
        return;
    }
    while (base < sRsRx.chunks && sRsRx.have[base]) {
        base++;
    }
    p[0] = MAGIC;
    p[1] = T_RS_ACK;
    p[2] = sRsRx.at;
    p[3] = sRsRx.kind;
    p[4] = base;
    memset(&p[5], 0, sizeof(uint32_t) * RS_ACK_WORDS);
    for (i = 0; i < 32u * RS_ACK_WORDS && base + i < sRsRx.chunks; i++) {
        if (sRsRx.have[base + i]) {
            p[5 + i / 32] |= 1u << (i % 32);
        }
    }
    rs_send(p, (int)sizeof(p));
    sRsRx.ackNs = SDL_GetTicksNS();
    sRsRx.dirty = 0;
}

/* receive(): the resync's packets. */
static void rs_packet(const uint8_t *pkt, int n, uint32_t type) {
    uint32_t w[8];
    memcpy(w, pkt, (size_t)(n < 32 ? n : 32));
    if (type == T_RS_PROPOSE && sMode == 2 && n >= 24) {
        uint64_t theirs = (uint64_t)w[3] | ((uint64_t)w[4] << 32), mine = Port_ResyncLayout();
        uint32_t answer[4] = {MAGIC, T_RS_ANSWER, w[2], 0};
        if (sRsState == RS_AGREED && w[2] == sRsAt) {
            answer[3] = 1;
        } else if (sRsState == RS_NONE) {
            int ok = mine != 0 && theirs == mine && w[2] > sRsNow + 4 && getenv("BT3_NET_NO_RESYNC") == NULL;
            if (ok) {
                sRsAt = w[2];
                sRsState = RS_AGREED;
                sRsCancelled = 0;
            }
            answer[3] = (uint32_t)ok;
            fprintf(stderr, "bt3: net: resync: the host proposes blank %u: %s\n", (unsigned)w[2],
                    ok ? "agreed" : mine == 0 || theirs != mine ? "refused (the two games' memory is laid out differently)" : "refused (too late)");
        }
        rs_send(answer, (int)sizeof(answer));
    } else if (type == T_RS_ANSWER && sMode == 1 && n >= 16) {
        if (sRsState == RS_PROPOSED && w[2] == sRsAt) {
            if (w[3]) {
                sRsState = RS_AGREED;
                fprintf(stderr, "bt3: net: resync: the other player's game agrees to blank %u\n", (unsigned)sRsAt);
            } else {
                fprintf(stderr, "bt3: net: resync: the other player's game refuses blank %u\n", (unsigned)sRsAt);
                sRsState = RS_NONE;
                sRsAt = 0;
                sRsNext = sRsNow + 1800;
            }
        }
    } else if (type == T_RS_CANCEL && sMode == 2 && n >= 12) {
        if (w[2] == sRsAt && sRsState == RS_AGREED) {
            fprintf(stderr, "bt3: net: resync: the host withdrew blank %u\n", (unsigned)sRsAt);
            sRsState = RS_NONE;
            sRsAt = 0;
            sRsCancelled = 1;
        }
    } else if (type == T_RS_CHUNK && n >= RS_HEAD) {
        uint32_t at = w[2], kind = w[3], total = w[4], index = w[5], len = w[6];
        if (sMode == 1 && sRsCancelAt != 0 && at == sRsCancelAt && at != sRsAt) {
            rs_cancel_send(at); /* (it agreed to a resync this side withdrew) */
            return;
        }
        if (sRsRx.done && at == sRsRx.at && kind == sRsRx.kind) {
            rs_ack_send(); /* (the sender has not heard that all of it arrived) */
            return;
        }
        if (at == 0 || at != sRsAt || total == 0 || total > (64u << 20) || len > RS_CHUNK || RS_HEAD + (int)len > n) {
            return;
        }
        if (sRsRx.at != at || sRsRx.kind != kind || sRsRx.total != total) {
            free(sRsRx.buf);
            free(sRsRx.have);
            memset(&sRsRx, 0, sizeof(sRsRx));
            sRsRx.at = at;
            sRsRx.kind = kind;
            sRsRx.total = total;
            sRsRx.chunks = (total + RS_CHUNK - 1) / RS_CHUNK;
            sRsRx.buf = malloc(total);
            sRsRx.have = calloc(sRsRx.chunks, 1);
            if (sRsRx.buf == NULL || sRsRx.have == NULL) {
                free(sRsRx.buf);
                free(sRsRx.have);
                memset(&sRsRx, 0, sizeof(sRsRx));
                return;
            }
        }
        if (index >= sRsRx.chunks || (uint64_t)index * RS_CHUNK + len > total ||
            (len != RS_CHUNK && index != sRsRx.chunks - 1)) {
            return;
        }
        if (!sRsRx.have[index]) {
            memcpy(sRsRx.buf + (size_t)index * RS_CHUNK, pkt + RS_HEAD, len);
            sRsRx.have[index] = 1;
            sRsRx.got++;
            sRsRx.lastNs = SDL_GetTicksNS();
        }
        sRsRx.dirty = 1;
        if (sRsRx.got == sRsRx.chunks) {
            sRsRx.done = 1;
            rs_ack_send();
        } else if (SDL_GetTicksNS() - sRsRx.ackNs > 3000000ull) {
            rs_ack_send();
        }
    } else if (type == T_RS_ACK && n >= 20) {
        uint32_t base = w[4], i, bits[RS_ACK_WORDS];
        if (sRsTx.acked == NULL || w[2] != sRsTx.at || w[3] != sRsTx.kind) {
            return;
        }
        memset(bits, 0, sizeof(bits));
        memcpy(bits, pkt + 20, (size_t)(n - 20 < (int)sizeof(bits) ? n - 20 : (int)sizeof(bits)));
        for (i = 0; i < base && i < sRsTx.chunks; i++) {
            if (!sRsTx.acked[i]) {
                sRsTx.acked[i] = 1;
                sRsTx.left--;
                sRsTx.progressNs = SDL_GetTicksNS();
            }
        }
        for (i = 0; i < 32u * RS_ACK_WORDS && base + i < sRsTx.chunks; i++) {
            if ((bits[i / 32] >> (i % 32) & 1) && !sRsTx.acked[base + i]) {
                sRsTx.acked[base + i] = 1;
                sRsTx.left--;
                sRsTx.progressNs = SDL_GetTicksNS();
            }
        }
    }
}

/* Sends `total` bytes as a blob of `kind` for the agreed blank; returns once the other side has all of it (1) or
   it could not be sent (0). */
static int rs_blob_send(uint32_t kind, const uint8_t *buf, uint32_t total) {
    uint8_t pkt[RS_HEAD + RS_CHUNK];
    uint64_t t0 = SDL_GetTicksNS();
    uint32_t cursor = 0;
    int ok = 0;

    memset(&sRsTx, 0, sizeof(sRsTx));
    sRsTx.at = sRsAt;
    sRsTx.kind = kind;
    sRsTx.total = total;
    sRsTx.chunks = (total + RS_CHUNK - 1) / RS_CHUNK;
    sRsTx.left = sRsTx.chunks;
    sRsTx.buf = buf;
    sRsTx.acked = calloc(sRsTx.chunks, 1);
    sRsTx.sent = calloc(sRsTx.chunks, sizeof(uint64_t));
    sRsTx.progressNs = t0;
    if (sRsTx.acked == NULL || sRsTx.sent == NULL) {
        goto out;
    }
    for (;;) {
        uint64_t now = SDL_GetTicksNS();
        uint32_t budget = 24, scanned = 0;
        if (sRsTx.left == 0) {
            ok = 1;
            break;
        }
        if (sGone || sRsCancelled || now - t0 > 60000000000ull || now - sRsTx.progressNs > 10000000000ull) {
            fprintf(stderr, "bt3: net: resync: sending stopped (%s; %u of %u pieces arrived)\n",
                    sGone ? "the other player left" : sRsCancelled ? "withdrawn" : "too slow",
                    (unsigned)(sRsTx.chunks - sRsTx.left), (unsigned)sRsTx.chunks);
            break;
        }
        while (budget > 0 && scanned < sRsTx.chunks) {
            uint32_t i = cursor;
            cursor = (cursor + 1) % sRsTx.chunks;
            scanned++;
            if (sRsTx.acked[i] || (sRsTx.sent[i] != 0 && now - sRsTx.sent[i] < 250000000ull)) {
                continue;
            }
            {
                uint32_t len = i == sRsTx.chunks - 1 ? total - i * RS_CHUNK : RS_CHUNK;
                uint32_t head[7] = {MAGIC, T_RS_CHUNK, sRsTx.at, kind, total, i, len};
                memcpy(pkt, head, RS_HEAD);
                memcpy(pkt + RS_HEAD, buf + (size_t)i * RS_CHUNK, len);
                rs_send(pkt, RS_HEAD + (int)len);
                sRsTx.sent[i] = now;
                budget--;
            }
        }
        if (!receive()) {
            net_idle_wait();
        }
        Gs_NetworkWait(1);
    }
out:
    free(sRsTx.acked);
    free(sRsTx.sent);
    memset(&sRsTx, 0, sizeof(sRsTx));
    return ok;
}

/* Waits for the blob of `kind` for the agreed blank; returns its bytes (owned by sRsRx) or NULL. */
static const uint8_t *rs_blob_recv(uint32_t kind, uint32_t *total) {
    uint64_t t0 = SDL_GetTicksNS();
    for (;;) {
        uint64_t now = SDL_GetTicksNS();
        if (sRsRx.done && sRsRx.at == sRsAt && sRsRx.kind == kind) {
            *total = sRsRx.total;
            return sRsRx.buf;
        }
        if (sGone || sRsCancelled || now - t0 > 60000000000ull ||
            now - (sRsRx.lastNs > t0 ? sRsRx.lastNs : t0) > 10000000000ull) {
            fprintf(stderr, "bt3: net: resync: receiving stopped (%s)\n",
                    sGone ? "the other player left" : sRsCancelled ? "withdrawn" : "nothing more came");
            return NULL;
        }
        if (sRsRx.dirty && sRsRx.at == sRsAt && now - sRsRx.ackNs > 3000000ull) {
            rs_ack_send();
        }
        if (!receive()) {
            net_idle_wait();
        }
        Gs_NetworkWait(1);
    }
}

/* The pages of the state, in order (region by region), and each one's checksum with this machine's own port
   variables counted as zeros. */
static uint32_t rs_pages(void) {
    int r, regions = Port_ResyncRegions();
    uint32_t count = 0;
    for (r = 0; r < regions; r++) {
        size_t n;
        Port_ResyncRegion(r, &n);
        count += (uint32_t)((n + RS_PAGE - 1) / RS_PAGE);
    }
    return count;
}

static uint64_t rs_page_hash(const uint8_t *p, size_t len) {
    uint8_t tmp[RS_PAGE];
    int k, keeps = Port_ResyncKeeps(), copied = 0;
    for (k = 0; k < keeps; k++) {
        size_t kn;
        const uint8_t *kp = Port_ResyncKeep(k, &kn);
        const uint8_t *a = kp > p ? kp : p, *b = kp + kn < p + len ? kp + kn : p + len;
        if (a < b) {
            if (!copied) {
                memcpy(tmp, p, len);
                copied = 1;
            }
            memset(tmp + (a - p), 0, (size_t)(b - a));
        }
    }
    return XXH3_64bits(copied ? tmp : p, len);
}

/* Fills `out` (rs_pages() entries) with the checksums; returns the checksum of them all. */
static uint64_t rs_hash_all(uint64_t *out) {
    int r, regions = Port_ResyncRegions();
    uint32_t k = 0;
    for (r = 0; r < regions; r++) {
        size_t n, off;
        const uint8_t *p = Port_ResyncRegion(r, &n);
        for (off = 0; off < n; off += RS_PAGE) {
            out[k++] = rs_page_hash(p + off, n - off < RS_PAGE ? n - off : RS_PAGE);
        }
    }
    return XXH3_64bits(out, (size_t)k * sizeof(uint64_t));
}

/* The joining side: the host's pages put in place. Returns 1 when the result is the host's state. */
static int rs_apply(const uint8_t *blob, uint32_t total, uint64_t *mine, uint32_t pages) {
    uint32_t rawLen, count, i, applied = 0, keeps = (uint32_t)Port_ResyncKeeps();
    mz_ulong got;
    uint8_t *raw, **kept;
    uint64_t want, after;
    const uint8_t *q;
    int ok = 0;

    if (total < 4) {
        return 0;
    }
    memcpy(&rawLen, blob, 4);
    if (rawLen < 16 || rawLen > (96u << 20) || (raw = malloc(rawLen)) == NULL) {
        return 0;
    }
    got = rawLen;
    if (mz_uncompress(raw, &got, blob + 4, total - 4) != MZ_OK || got != rawLen) {
        fprintf(stderr, "bt3: net: resync: the host's pages could not be unpacked\n");
        free(raw);
        return 0;
    }
    memcpy(&i, raw, 4);
    memcpy(&count, raw + 4, 4);
    memcpy(&want, raw + 8, 8);
    if (i != RS_MARK) {
        free(raw);
        return 0;
    }
    kept = calloc(keeps + 1, sizeof(*kept));
    for (i = 0; kept != NULL && i < keeps; i++) { /* this machine's own port variables, as they are now */
        size_t kn;
        uint8_t *kp = Port_ResyncKeep((int)i, &kn);
        kept[i] = malloc(kn);
        if (kept[i] != NULL) {
            memcpy(kept[i], kp, kn);
        }
    }
    q = raw + 16;
    for (i = 0; i < count; i++) {
        uint32_t region, page;
        size_t n, len;
        uint8_t *p;
        if (q + 8 > raw + rawLen) {
            break;
        }
        memcpy(&region, q, 4);
        memcpy(&page, q + 4, 4);
        q += 8;
        if ((int)region >= Port_ResyncRegions()) {
            break;
        }
        p = Port_ResyncRegion((int)region, &n);
        if ((size_t)page * RS_PAGE >= n) {
            break;
        }
        len = n - (size_t)page * RS_PAGE < RS_PAGE ? n - (size_t)page * RS_PAGE : RS_PAGE;
        if (q + len > raw + rawLen) {
            break;
        }
        memcpy(p + (size_t)page * RS_PAGE, q, len);
        q += len;
        applied++;
    }
    for (i = 0; kept != NULL && i < keeps; i++) {
        size_t kn;
        uint8_t *kp = Port_ResyncKeep((int)i, &kn);
        if (kept[i] != NULL) {
            memcpy(kp, kept[i], kn);
            free(kept[i]);
        }
    }
    free(kept);
    after = rs_hash_all(mine);
    ok = after == want;
    fprintf(stderr, "bt3: net: resync: %u pages of the host's state put in place (%u of %u differed); %s\n", (unsigned)applied,
            (unsigned)count, (unsigned)pages, ok ? "the two games are the same again" : "the result still differs");
    free(raw);
    return ok;
}

/* The host: the pages where the other side's checksums differ from its own, packed. NULL when the two lists do not
   describe the same memory. */
static uint8_t *rs_pack(const uint8_t *theirs, uint32_t theirLen, uint64_t *mine, uint32_t pages, uint32_t *outLen) {
    uint64_t all = rs_hash_all(mine), rawCap, *other = (uint64_t *)(void *)0;
    uint32_t count = 0, k = 0, head;
    int r, regions = Port_ResyncRegions();
    uint8_t *raw, *out, *w;
    mz_ulong packed;

    if (theirLen != 8 + (uint64_t)pages * 8) {
        return NULL;
    }
    memcpy(&head, theirs, 4);
    if (head != RS_MARK) {
        return NULL;
    }
    memcpy(&head, theirs + 4, 4);
    if (head != pages) {
        return NULL;
    }
    other = malloc((size_t)pages * 8);
    if (other == NULL) {
        return NULL;
    }
    memcpy(other, theirs + 8, (size_t)pages * 8);
    for (k = 0; k < pages; k++) {
        count += other[k] != mine[k];
    }
    rawCap = 16 + (uint64_t)count * (8 + RS_PAGE);
    raw = malloc((size_t)rawCap);
    if (raw == NULL) {
        free(other);
        return NULL;
    }
    head = RS_MARK;
    memcpy(raw, &head, 4);
    memcpy(raw + 4, &count, 4);
    memcpy(raw + 8, &all, 8);
    w = raw + 16;
    k = 0;
    for (r = 0; r < regions; r++) {
        size_t n, off;
        const uint8_t *p = Port_ResyncRegion(r, &n);
        uint32_t page = 0;
        for (off = 0; off < n; off += RS_PAGE, page++, k++) {
            size_t len = n - off < RS_PAGE ? n - off : RS_PAGE;
            if (other[k] == mine[k]) {
                continue;
            }
            memcpy(w, &r, 4);
            memcpy(w + 4, &page, 4);
            memcpy(w + 8, p + off, len);
            w += 8 + len;
        }
    }
    free(other);
    {
        uint32_t rawLen = (uint32_t)(w - raw);
        packed = mz_compressBound(rawLen);
        out = malloc(4 + packed);
        if (out == NULL || mz_compress2(out + 4, &packed, raw, rawLen, 1) != MZ_OK) {
            free(out);
            free(raw);
            return NULL;
        }
        memcpy(out, &rawLen, 4);
        *outLen = 4 + (uint32_t)packed;
        fprintf(stderr, "bt3: net: resync: %u of %u pages differ (%u bytes, %u packed)\n", (unsigned)count, (unsigned)pages,
                (unsigned)rawLen, (unsigned)packed);
    }
    free(raw);
    return out;
}

/* Both sides at the agreed blank, with every input before it known: the resync itself. */
static void rs_run(unsigned tick) {
    uint32_t pages = rs_pages(), len = 0;
    uint64_t *mine = malloc((size_t)(pages ? pages : 1) * 8), t0 = SDL_GetTicksNS();
    int ok = 0;

    fprintf(stderr, "bt3: net: resync: at blank %u (%u pages of state)\n", tick, (unsigned)pages);
    Port_UiBanner("Resynchronizing with the other player...", 0);
    if (mine != NULL && pages != 0) {
        if (sMode == 2) {
            uint8_t *list = malloc(8 + (size_t)pages * 8);
            if (list != NULL) {
                uint32_t mark = RS_MARK;
                const uint8_t *blob;
                rs_hash_all(mine);
                memcpy(list, &mark, 4);
                memcpy(list + 4, &pages, 4);
                memcpy(list + 8, mine, (size_t)pages * 8);
                if (rs_blob_send(RS_KIND_HASHES, list, 8 + pages * 8) && (blob = rs_blob_recv(RS_KIND_PAGES, &len)) != NULL) {
                    ok = rs_apply(blob, len, mine, pages);
                    Port_RollForget(); /* (the saves lead to the state that was replaced) */
                }
                free(list);
            }
        } else {
            const uint8_t *theirs = rs_blob_recv(RS_KIND_HASHES, &len);
            if (theirs != NULL) {
                uint32_t outLen = 0;
                uint8_t *out = rs_pack(theirs, len, mine, pages, &outLen);
                if (out != NULL) {
                    ok = rs_blob_send(RS_KIND_PAGES, out, outLen);
                    free(out);
                }
            }
        }
    }
    free(mine);
    Gs_NetworkWait(0);
    Port_UiBanner(NULL, 0);
    fprintf(stderr, "bt3: net: resync: %s after %u ms\n", ok ? "done" : "failed", (unsigned)((SDL_GetTicksNS() - t0) / 1000000ull));
    sRsIgnore = (uint32_t)tick;
    sRsState = RS_NONE;
    sRsAt = 0;
    sRsNext = (uint32_t)tick + 600;
    if (ok) {
        sRsOk++;
        sApartAt = 0; /* (a new difference is noticed and dealt with again) */
        Port_UiNotice(PortOnline_Text("The two games are synchronized again."));
    }
}
