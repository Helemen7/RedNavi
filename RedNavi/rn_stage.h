// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 szaaamerik and RedNavi contributors
// Staged frames: which display surface holds the finished frame of which IOSurface, and what each head shows. Each head has three surfaces of its own, as the interface to the Metal plug-in
// has it (rn_uapi.h: RN_PRESENT_LEASE and RN_PRESENT_LEASE_P1). No registers here: tests/host/stage_test.cpp runs it. The caller holds the lock (modeLock).
#ifndef RN_STAGE_H
#define RN_STAGE_H

#include <stdint.h>

namespace rn_stage {

constexpr uint32_t head_max = 2, surface_max = 6, one_head = 3;      // surfaces of a head

enum Stat : uint32_t { tx_flipped, tx_pending, tx_nothing, commit_pending, commit_rest, tx_timeout, stat_count };
enum Result : uint32_t { done, not_staged, flip_failed };

struct Frame { uint32_t id, committed; uint64_t stamp; };            // index = display surface number; id 0 = free
struct Head {
    bool on;
    uint32_t front, prev;       // the surface the head was last told to scan out, and the one before it (a non-waiting flip may not have latched yet)
    uint32_t pending;           // an IOSurface WindowServer showed before its frame was committed: the commit flips to it
    uint32_t front_id;          // the IOSurface whose frame is on the head (0: none known); a later commit for it is the rest of that frame
    uint32_t expiries;          // transactions in a row whose wait for the previous flip ran out
    uint32_t flips {0};         // since the head came on, for "dual-watch"
};
struct Pool {
    Frame staged[surface_max] {};
    Head heads[head_max] {{true, 0, 0, 0, 0, 0}, {}};
    uint64_t clock {0};
    uint32_t stats[stat_count] {};
};

// The surface a head shows when nobody stages frames for it.
constexpr uint32_t home(uint32_t head) { return head ? one_head : 0; }

inline void flipped(Head &h, uint32_t surface) {
    if (surface != h.front) h.prev = h.front;
    h.front = surface;
    h.flips++;
}

// scanned: the surface each head's engine reads now, -1 if unknown.
inline bool shown(const Pool &p, uint32_t surface, const int (&scanned)[head_max]) {
    for (uint32_t i = 0; i < head_max; i++) {
        const Head &h = p.heads[i];
        if (h.on && (h.front == surface || scanned[i] == static_cast<int>(surface) || (scanned[i] < 0 && h.prev == surface))) return true;
    }
    return false;
}

// Forgets all staged frames; the heads go on showing what they show.
inline void drop(Pool &p) {
    for (auto &f : p.staged) f = {};
    for (auto &h : p.heads) h.pending = h.front_id = 0;
}

// The first head shows none of the surfaces above its three. It can, for a moment, after the second head has gone.
inline bool high_dark(const Pool &p, int scanned) {
    return p.heads[0].front < one_head && scanned < static_cast<int>(one_head) && (scanned >= 0 || p.heads[0].prev < one_head);
}
// Before the second head starts again: frames that were left up there when it went. Their IOSurfaces may never come back, and then nothing else lets go of them.
inline void sweep(Pool &p) {
    if (!p.heads[1].on) for (uint32_t i = one_head; i < surface_max; i++) if (p.staged[i].id != p.heads[0].pending) p.staged[i] = {};
}
inline bool high_free(const Pool &p, int scanned) {
    if (!high_dark(p, scanned)) return false;
    for (uint32_t i = one_head; i < surface_max; i++) if (p.staged[i].id) return false;
    return true;
}

// The second head starts on its own surface, if nothing is in the way there.
inline bool head_on(Pool &p, int scanned) {
    if (!high_free(p, scanned)) return false;
    p.heads[1] = {true, home(1), home(1), 0, 0, 0};
    return true;
}

// A surface of `head` for the next frame of IOSurface `id`: the one it already holds, else a free one, else that of the oldest frame, which is superseded. Frames of an IOSurface the head has
// never shown (known(id) is false) go first. -1: none.
template <class Known> int lease(Pool &p, uint32_t id, uint32_t head, const int (&scanned)[head_max], Known known) {
    if (!id || head >= head_max || !p.heads[head].on) return -1;
    int best = -1;
    for (uint32_t i = home(head); i < home(head) + one_head; i++) {
        if (shown(p, i, scanned)) continue;
        const Frame &f = p.staged[i];
        if (f.id == id) { best = static_cast<int>(i); break; }
        if (best < 0) { best = static_cast<int>(i); continue; }
        const Frame &b = p.staged[best];
        if (!b.id) continue;
        const bool kf = f.id && known(f.id), kb = known(b.id);
        if (!f.id || (!kf && kb) || (kf == kb && f.stamp < b.stamp)) best = static_cast<int>(i);
    }
    if (best < 0) return -1;
    for (auto &f : p.staged) if (f.id == id) f = {};
    p.staged[best] = {id, 0, ++p.clock};
    return best;
}

inline int lease(Pool &p, uint32_t id, uint32_t head, const int (&scanned)[head_max]) { return lease(p, id, head, scanned, [](uint32_t) { return true; }); }

// The frame is finished. flip(head, surface) makes the head scan the surface out and calls flipped(); false: it could not.
// A head that was told to show this IOSurface before (its transaction can come before the plug-in's command buffer has finished) gets it now. A commit for the IOSurface already on a head is
// the rest of that frame: CoreDisplay draws one frame in about three command buffers, and the transaction comes before the later ones finish.
template <class Flip> Result commit(Pool &p, uint32_t surface, uint32_t id, Flip flip) {
    if (surface >= surface_max || !id || p.staged[surface].id != id) return not_staged;     // evicted since the lease
    p.staged[surface].committed = 1;
    p.staged[surface].stamp = ++p.clock;
    bool used = false;
    for (uint32_t i = 0; i < head_max; i++) {
        Head &h = p.heads[i];
        const bool pending = h.pending == id;
        if (!h.on || (!pending && h.front_id != id)) continue;
        if (pending) h.pending = 0;                                  // else it waits for another IOSurface, whose commit has to find it
        if (surface != h.front && !flip(i, surface)) return flip_failed;
        h.front_id = id;
        p.stats[pending ? commit_pending : commit_rest]++;
        used = true;
    }
    if (used) p.staged[surface] = {};
    return done;
}

// WindowServer shows IOSurface `id` on a head: its finished frame. None finished: commit() flips when it arrives. None at all: the frame on the display is already it.
template <class Flip> Result show(Pool &p, uint32_t head, uint32_t id, Flip flip) {
    Head &h = p.heads[head];
    uint32_t at = 0;                                                 // lease() keeps one surface for an IOSurface at most
    while (at < surface_max && p.staged[at].id != id) at++;
    const bool leased = at < surface_max;
    // The same IOSurface on both screens (mirroring): the first one's transaction used the frame up.
    const Head &twin = p.heads[head ? 0 : 1];
    if (!leased && id && twin.front_id == id && h.front != twin.front) {
        h.pending = 0;
        if (!flip(head, twin.front)) return flip_failed;
        h.front_id = id;
        p.stats[tx_flipped]++;
        return done;
    }
    h.pending = leased && !p.staged[at].committed ? id : 0;
    if (!leased || h.pending) {
        if (!leased) h.front_id = id;
        p.stats[leased ? tx_pending : tx_nothing]++;
        return done;
    }
    if (at != h.front && !flip(head, at)) return flip_failed;
    p.staged[at] = {};
    h.front_id = id;
    p.stats[tx_flipped]++;
    return done;
}

}  // namespace rn_stage

#endif
