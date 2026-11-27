#pragma once
// =====================================================================
//  SynthMiner  --  the route finder, as the low power core runs it
// ---------------------------------------------------------------------
//  One search over one 8x8x8 window, from the cell a creature is
//  standing in to the cell it wants to reach, with the costs the game
//  handed in. Nothing else.
//
//  WHY THIS FILE IS SEPARATE FROM game/pathfind.c. pathfind.c is the
//  HP side: it samples the world, fills the mailbox, submits and polls.
//  This is the search, and it is compiled by three different things:
//
//      - the LP core binary (ulp/ulp_main.c compiles it in), which is
//        bare-metal RV32 with no allocator and no FPU;
//      - tools/pathfindcheck.c, the host check that proves the search
//        finds the paths it is supposed to find, without a badge;
//      - nothing in app.so, which never searches -- that is the point of
//        having another core do it.
//
//  So everything here has to be legal in all three: fixed static arrays
//  and no allocation, integers only, no world access (the map arrives in
//  the request), no engine, no graceloader call. That is not a style
//  preference; the LP core cannot reach PSRAM or flash at all, so a
//  malloc here would not be slow, it would not exist.
//
//  THE SAME SOURCE IS THE ABI. The host check and the coprocessor run
//  byte-identical code, so "the emulator agrees with the badge" is a
//  property of the build rather than a thing somebody has to remember
//  to keep true.
// =====================================================================

#include <stdbool.h>
#include <stdint.h>

#include "graceloader_ulp.h"

// Run the search described by `req` and write the answer into `res`.
//
// Everything the search needs is in the request, including the cost
// tables, so this is a pure function of its input: the same request
// always produces the same answer, which is what makes a replay of a
// farm reproduce the walk of every animal in it.
//
// THIS DOES NOT PUBLISH THE ANSWER. It clears res->res_seq on the way
// in and leaves it cleared; pathfind_core_publish() is what makes the
// reply visible to the HP core. Splitting the two is not tidiness:
// res_seq is the flag that says "the rest of this struct is valid", so
// anything written after it -- the cycle count the LP core stamps, for
// instance -- is something the HP core may never see. The caller times
// the search, writes res->cycles, and publishes.
void pathfind_core_solve(graceloader_ulp_path_req_t const* req, graceloader_ulp_path_res_t* res);

// Hand the filled-in reply over: res->res_seq becomes req->req_seq, and
// nothing the solver wrote can be reordered after that store.
void pathfind_core_publish(graceloader_ulp_path_req_t const* req, graceloader_ulp_path_res_t* res);

// The window is 8^3 and the search is bounded by max_expansions, so the
// worst case is known at build time. This is the number of cells the
// search may close before it gives up, and the host check asserts the
// search actually stops there instead of trusting it.
#define PATHFIND_CORE_MAX_EXPANSIONS 512u
