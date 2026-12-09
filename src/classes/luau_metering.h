// GDLuau metering (ColonyLUA): what the watchdog needs from the Luau call
// frames and bytecode. Kept apart from luau_vm.cpp because it reads VM
// internals (lstate.h, lobject.h), whose macros clash with the bindings.
#pragma once

#include <lua.h>

#include <cstddef>
#include <cstdint>

namespace gdluau {

// Where the code of the current frame goes on after the last safepoint: the
// start of the straight-line run the next safepoint will close.
struct RunCursor {
    const void *thread = nullptr;
    const void *frame = nullptr;   // CallInfo*
    const void *closure = nullptr; // Closure*
    int start = 0;                 // instruction index
    bool valid = false;
};

// Recent code positions (proto, instruction index): each safepoint pushes
// where it is and where the code goes on. Used to name the script line of an
// error raised later than the operation that caused it.
struct PositionRing {
    static const int SIZE = 64;
    const void *proto[SIZE] = {};
    int pc[SIZE] = {};
    int64_t count = 0;
    bool frozen = false;

    void clear();
    void push(const void *p, int at);
};

// Called at a safepoint of thread `L`. Returns the number of instructions run
// since the previous safepoint (at least 1; an upper bound: the whole run from
// where the frame went on, or from the start of the function when that is not
// known), then moves the cursor past this safepoint and records the positions.
// A safepoint reached from C (the pattern matcher) returns 1 and records nothing.
int64_t advance_run(lua_State *L, RunCursor &cursor, PositionRing &ring);

// Line in chunk `chunkname` of the newest position recorded before `limit`
// (a ring count), or -1.
int64_t ring_line(const PositionRing &ring, int64_t limit, const char *chunkname);

} // namespace gdluau
