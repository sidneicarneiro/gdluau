// GDLuau metering (ColonyLUA), see luau_metering.h.
//
// Luau only reaches the interrupt callback at safepoints: CALL, RETURN and the
// loop back edges (JUMPBACK, FORNLOOP, FORGLOOP, JUMPX). Between two of them the
// code runs straight forward through one function (every backward jump is one
// of those instructions). So the instructions run between two safepoints are
// the ones from where the frame went on after the previous safepoint up to the
// current one: advance_run measures that and remembers where the code goes on.
#include "luau_metering.h"

#include "lobject.h"
#include "lstate.h"
#include "ldebug.h"
#include "Luau/Bytecode.h"

#include <cstring>

namespace gdluau {

void PositionRing::clear() {
    count = 0;
    frozen = false;
}

void PositionRing::push(const void *p, int at) {
    if (frozen || p == nullptr)
        return;
    int slot = int(count % SIZE);
    proto[slot] = p;
    pc[slot] = at;
    count++;
}

static bool is_lua_frame(const CallInfo *ci) {
    return ttisfunction(ci->func) && !clvalue(ci->func)->isC;
}

int64_t advance_run(lua_State *L, RunCursor &cursor, PositionRing &ring) {
    CallInfo *ci = L->ci;
    if (!is_lua_frame(ci))
        return 1;
    Closure *cl = clvalue(ci->func);
    Proto *p = cl->l.p;
    // VM_INTERRUPT moved savedpc past the instruction that reached the safepoint.
    int at = int(ci->savedpc - p->code) - 1;
    if (at < 0 || at >= p->sizecode)
        return 1;

    int64_t run = at + 1; // unknown resume point: count from the function start
    if (cursor.valid && cursor.thread == L && cursor.frame == ci && cursor.closure == cl && cursor.start <= at)
        run = at - cursor.start + 1;

    ring.push(p, at);
    Instruction insn = p->code[at];
    int next = at + 1;
    cursor.valid = true;
    cursor.thread = L;
    cursor.frame = ci;
    cursor.closure = cl;
    switch (LUAU_INSN_OP(insn)) {
        case LOP_JUMPBACK:
        case LOP_FORNLOOP:
        case LOP_FORGLOOP: {
            int target = at + 1 + LUAU_INSN_D(insn);
            cursor.start = target < next ? target : next;
            ring.push(p, cursor.start);
            break;
        }
        case LOP_JUMPX: {
            int target = at + 1 + LUAU_INSN_E(insn);
            cursor.start = target < next ? target : next;
            ring.push(p, cursor.start);
            break;
        }
        case LOP_CALL:
        case LOP_CALLFB: {
            // A C function comes back here; a Lua function starts its own run
            // (another frame) and its RETURN moves the cursor back here.
            cursor.start = next;
            const TValue *fn = ci->base + LUAU_INSN_A(insn);
            if (fn < L->top && ttisfunction(fn) && !clvalue(fn)->isC)
                ring.push(clvalue(fn)->l.p, 0);
            break;
        }
        case LOP_RETURN: {
            cursor.valid = false;
            if (ci > L->base_ci) {
                CallInfo *caller = ci - 1;
                if (is_lua_frame(caller)) {
                    Closure *ccl = clvalue(caller->func);
                    Proto *cp = ccl->l.p;
                    int resume = int(caller->savedpc - cp->code);
                    if (resume >= 0 && resume <= cp->sizecode) {
                        cursor.valid = true;
                        cursor.frame = caller;
                        cursor.closure = ccl;
                        cursor.start = resume;
                        ring.push(cp, resume);
                    }
                }
            }
            break;
        }
        default:
            cursor.start = next;
            break;
    }
    return run;
}

int64_t ring_line(const PositionRing &ring, int64_t limit, const char *chunkname) {
    if (chunkname == nullptr)
        return -1;
    if (limit > ring.count)
        limit = ring.count;
    int64_t oldest = limit > PositionRing::SIZE ? limit - PositionRing::SIZE : 0;
    for (int64_t i = limit - 1; i >= oldest; i--) {
        int slot = int(i % PositionRing::SIZE);
        const Proto *p = static_cast<const Proto *>(ring.proto[slot]);
        if (p == nullptr || p->source == nullptr || p->sizecode <= 0)
            continue;
        if (strcmp(getstr(p->source), chunkname) != 0)
            continue;
        int at = ring.pc[slot];
        if (at >= p->sizecode)
            at = p->sizecode - 1;
        if (at < 0)
            at = 0;
        int line = luaG_getline(const_cast<Proto *>(p), at);
        if (line > 0)
            return line;
    }
    return -1;
}

} // namespace gdluau
