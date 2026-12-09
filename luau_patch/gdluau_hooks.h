// GDLuau metering hooks shared by the patched Luau files (luau_patch/) and LuauVM
// (src/classes/luau_vm.cpp).
//
// Some VM operations do work that grows with a string's length but neither
// allocate nor reach a safepoint: ordering two strings (`<`, `<=`, table.sort)
// and turning a string into a number (arithmetic on a string, numeric library
// arguments, tonumber), interning a string that already exists, and the string
// library's pattern matching and split, whose loops scan a whole string between
// two safepoints. Walking a table's slots (next, `for k, v in t`, table.clear,
// table.maxn) is the same kind of work: an emptied table keeps its capacity.
// The patched files meter them in bytes (one byte per table slot):
//   * each operation adds the bytes it processed to gdluau_scan_pending, which
//     LuauVM charges to the instruction budget at the next safepoint;
//   * gdluau_scan_allowance is how many bytes the running script may still
//     process. When an operation would go past it, the work is skipped (a
//     neutral result is returned) and gdluau_scan_exhausted is set: LuauVM then
//     ends the script at its next safepoint, before any call or action, so the
//     skipped result can never be observed by the host.
// One thread runs one VM at a time; LuauVM sets these before each call.
#pragma once

#include <stdint.h>

struct lua_State;

extern thread_local int64_t gdluau_scan_pending;
extern thread_local int64_t gdluau_scan_allowance;
extern thread_local bool gdluau_scan_exhausted;

// Called after a string comparison made through luaV_lessthan/luaV_lessequal
// (operators on the slow path, table.sort, lua_lessthan). May raise the budget
// error at once. nullptr = no metering.
extern void (*gdluau_scan_hook)(lua_State* L);

// Called where L is known but an error cannot be raised (interning a string)
// when the work just done spent the budget: charges it and notes the lines
// running now for the overflow report. The error comes at the next safepoint.
// nullptr = no metering.
extern void (*gdluau_scan_note)(lua_State* L);

// Takes `bytes` from the allowance. Returns false (and marks the budget as
// spent) when the script cannot pay for them: the caller skips the work.
inline bool gdluau_scan_take(int64_t bytes)
{
    if (bytes > gdluau_scan_allowance)
    {
        gdluau_scan_allowance = 0;
        gdluau_scan_exhausted = true;
        return false;
    }
    gdluau_scan_allowance -= bytes;
    gdluau_scan_pending += bytes;
    return true;
}

// Takes `bytes` for work done where an error can be raised (the string
// library): when the script cannot pay, the budget error is raised at once.
inline void gdluau_scan_charge(lua_State* L, int64_t bytes)
{
    if (!gdluau_scan_take(bytes) && gdluau_scan_hook != nullptr)
        gdluau_scan_hook(L);
}
