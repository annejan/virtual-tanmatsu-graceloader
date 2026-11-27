// SPDX-License-Identifier: MIT
// The A* the LP core runs. See game/pathfind_core.h for why this is a
// separate file and what it is not allowed to use.
//
// SHAPE OF THE SEARCH. A binary min-heap over (f, cell) pairs with a real
// decrease-key: a cell is in the heap at most once, and finding a cheaper
// route to a cell already in it moves that entry up rather than adding a
// second one.
//
// WHY NOT THE CHEAPER LOOKING VERSION. The usual shortcut is lazy
// deletion -- push a cell again for every improvement and ignore the stale
// pops -- which needs no position array and is genuinely less code. It is
// wrong here because of the word "bounded": a cell can be improved as many
// times as there are routes to it, so the number of pushes is not bounded
// by the number of cells. In a window full of water with a wall across it
// the search wants to push several times the number of cells it can hold,
// and an array that is full has to either grow (there is no allocator) or
// drop the push (there is no answer, and no message saying so). A heap that
// can hold every cell, and only every cell, is the same amount of memory
// and cannot fail quietly.
//
// WHY IT FITS. Everything is a fixed array sized by the window: 512 cells
// of g-score, came-from and closed flags, and a heap of at most 512
// entries with a position array to index them. No allocator, because the
// LP core has nothing to allocate from; no recursion, because the LP core
// has a stack that ends where the mailbox begins.

#include "game/pathfind_core.h"

#define SIDE   GRACELOADER_ULP_PATH_SIDE
#define CELLS  GRACELOADER_ULP_PATH_CELLS
#define COLUMNS GRACELOADER_ULP_PATH_COLUMNS
#define NODES  GRACELOADER_ULP_PATH_MAX_NODES
#define STEPS  GRACELOADER_ULP_STEP_COUNT

// "No route here yet", in the same units as the cost tables. Costs are
// uint8 and a route can be at most 512 of them long, so uint16 g-scores
// cannot overflow and 0xFFFF is safely larger than any real route.
#define G_INF 0xFFFFu

// One entry per cell, because that is all there can be: a cell is either in
// the heap once or not in it. This is the whole reason the heap cannot
// overflow -- its size is a property of the window, not of the map.
#define HEAP_MAX CELLS

// --- Static state ------------------------------------------------------
//
// Not re-allocated per search, because there is no allocator; re-initialised
// per search instead, which for 512 cells is a few hundred cycles and is
// nothing next to the search itself.
static uint16_t s_g[CELLS];       // best known cost to reach a cell
static uint16_t s_came[CELLS];    // the cell the best route came from
static uint8_t s_closed[CELLS];   // 1 once the search has committed to a cell
static uint16_t s_heap_f[HEAP_MAX];
static uint16_t s_heap_i[HEAP_MAX];
static int16_t s_heap_pos[CELLS]; // where a cell is in the heap, -1 if it is not
static uint16_t s_heap_n;

// Cost of entering a cell: material cost plus the cost of the height
// change, folded into one table at the start of the search so the inner
// loop is a single index. 0xFF means "no".
static uint8_t s_enter[4][STEPS];

// The cheapest step there is, which is what the heuristic has to be built
// out of or it stops being a lower bound.
static uint8_t s_step_min;

// Which of the eight horizontal neighbours of each cell are inside the
// window, and how high a step of a given height change is called. Built
// once per boot of the blob: it depends only on the window, not on the
// world, and the LP core boots once and answers thousands of requests.
static uint8_t s_hmask[CELLS];
static bool s_hmask_ready;

// The eight horizontal directions, as index deltas and as (dx, dz). Index
// order is ((y * SIDE) + z) * SIDE + x, so a step along x is +-1 and a
// step along z is +-SIDE, and a direction is one addition.
static const int8_t k_dx[8] = {1, 1, 0, -1, -1, -1, 0, 1};
static const int8_t k_dz[8] = {0, 1, 1, 1, 0, -1, -1, -1};
static const int8_t k_hoff[8] = {0 + 1, SIDE + 1, SIDE, SIDE - 1, 0 - 1, -SIDE - 1, -SIDE, -SIDE + 1};

// Height changes the search will consider, and what each one is called in
// the cost table. Anything above +1 is not a step a mob can take, and
// anything below -3 is all the same "you fall a long way" to the search.
#define DY_MIN (-3)
#define DY_MAX 1
#define DY_COUNT (DY_MAX - DY_MIN + 1)
static const int8_t k_dy[DY_COUNT] = {-3, -2, -1, 0, 1};
static const uint8_t k_step_of_dy[DY_COUNT] = {
    GRACELOADER_ULP_STEP_DROP3,
    GRACELOADER_ULP_STEP_DOWN2,
    GRACELOADER_ULP_STEP_DOWN1,
    GRACELOADER_ULP_STEP_FLAT,
    GRACELOADER_ULP_STEP_UP1,
};

static int ipos(int v) {
    return v < 0 ? -v : v;
}

// --- Cell geometry -----------------------------------------------------

static int cell_x(int i) {
    return i & (SIDE - 1);
}
static int cell_z(int i) {
    return (i >> 3) & (SIDE - 1);
}
static int cell_y(int i) {
    return i >> 6;  // SIDE * SIDE == 64
}

// CAN A CREATURE STAND HERE. A cell it is not inside and a floor it is on:
// a mob stands in air or in water, and needs something solid under it.
//
// That last half is what makes the whole search mean something. Without
// it the search would happily route a creature through a cell with nothing
// under it, which is a route into the air and the reason a pathfinder can
// find a way through a room and still not be able to walk across it.
//
// A BLOCKED floor is not a floor either: the top of a fence is solid, and
// standing on it is exactly what a pen is there to prevent.
//
// THE BOTTOM LAYER NEEDS SOMETHING THE MAP DOES NOT HAVE. Whether a cell has
// a floor is a question about the cell below it, and for the lowest layer of
// the window that cell is outside the window. req->base_mask is the answer
// the game supplies from the world it sampled: one bit per column, set when
// the block under the bottom layer is solid.
static bool walkable(uint8_t const* occ, int i) {
    if (i < 0 || i >= CELLS) return false;
    uint8_t const here = occ[i];
    return here != GRACELOADER_ULP_MAT_SOLID && here != GRACELOADER_ULP_MAT_BLOCKED;
}

static bool has_floor(graceloader_ulp_path_req_t const* req, int i) {
    if (i < 0 || i >= CELLS) return false;
    if (i >= COLUMNS) return req->occ[i - COLUMNS] == GRACELOADER_ULP_MAT_SOLID;
    int const col = i;  // the bottom layer: z * SIDE + x is the index itself
    return (req->base_mask[col >> 3] & (uint8_t)(1u << (col & 7))) != 0;
}

// A cell the search may move INTO, which is standable plus one exception.
//
// WATER IS THE EXCEPTION, and it is there for lakes: the surface of a pond
// has no solid block under it, so a rule that demanded one would make every
// body of water deeper than one block impassable, and a zombie on the far
// bank of a lake would answer "no route" while standing in three blocks of
// water it could swim across. A mob can float, so a water cell is enterable
// whether or not it has a floor -- and cost_mat[WATER] is what makes it the
// last resort rather than the first one.
static bool enterable(graceloader_ulp_path_req_t const* req, int i) {
    if (!walkable(req->occ, i)) return false;
    if (req->occ[i] == GRACELOADER_ULP_MAT_WATER) return true;
    return has_floor(req, i);
}

static void build_hmask(void) {
    for (int i = 0; i < CELLS; i++) {
        int const x = cell_x(i), z = cell_z(i);
        uint8_t mask = 0;
        for (int k = 0; k < 8; k++) {
            int const nx = x + k_dx[k], nz = z + k_dz[k];
            if (nx >= 0 && nx < SIDE && nz >= 0 && nz < SIDE) mask |= (uint8_t)(1u << k);
        }
        s_hmask[i] = mask;
    }
    s_hmask_ready = true;
}

// --- The heap ----------------------------------------------------------
//
// The two sifts both maintain s_heap_pos, which is what makes decrease-key
// possible at all: without knowing where a cell is, "make this entry
// cheaper" means "add another entry".

// Move the entry at k up until its parent is no worse than it.
static void heap_up(uint16_t k) {
    uint16_t const f = s_heap_f[k];
    uint16_t const i = s_heap_i[k];

    while (k > 0) {
        uint16_t const p = (uint16_t)((k - 1u) >> 1);
        if (s_heap_f[p] <= f) break;
        s_heap_f[k] = s_heap_f[p];
        s_heap_i[k] = s_heap_i[p];
        s_heap_pos[s_heap_i[k]] = (int16_t)k;
        k            = p;
    }
    s_heap_f[k]   = f;
    s_heap_i[k]   = i;
    s_heap_pos[i] = (int16_t)k;
}

// Move the entry at k down until both children are no worse than it.
static void heap_down(uint16_t k) {
    uint16_t const f = s_heap_f[k];
    uint16_t const i = s_heap_i[k];

    for (;;) {
        uint16_t c = (uint16_t)(2u * k + 1u);
        if (c >= s_heap_n) break;
        if (c + 1u < s_heap_n && s_heap_f[c + 1u] < s_heap_f[c]) c++;
        if (s_heap_f[c] >= f) break;
        s_heap_f[k] = s_heap_f[c];
        s_heap_i[k] = s_heap_i[c];
        s_heap_pos[s_heap_i[k]] = (int16_t)k;
        k           = c;
    }
    s_heap_f[k]   = f;
    s_heap_i[k]   = i;
    s_heap_pos[i] = (int16_t)k;
}

// Put (f, i) in the heap: appended if it is not in it, and its entry moved
// up if it already is. The second case is only ever reached with a smaller
// f, because the caller only calls this after lowering s_g[i].
static void heap_push(uint16_t f, uint16_t i) {
    if (s_heap_pos[i] >= 0) {
        uint16_t const k = (uint16_t)s_heap_pos[i];
        s_heap_f[k] = f;
        heap_up(k);
        return;
    }

    // Cannot happen -- s_heap_n only grows when a cell that is not in the
    // heap is added, and there are CELLS cells -- but a heap that overflows
    // silently is the exact failure this design exists to avoid, so it is
    // checked rather than assumed.
    if (s_heap_n >= HEAP_MAX) return;

    uint16_t const k = s_heap_n++;
    s_heap_f[k] = f;
    s_heap_i[k] = i;
    heap_up(k);
}

static bool heap_pop(uint16_t* f, uint16_t* i) {
    if (s_heap_n == 0) return false;

    *f = s_heap_f[0];
    *i = s_heap_i[0];
    s_heap_pos[*i] = -1;

    s_heap_n--;
    if (s_heap_n == 0) return true;

    s_heap_f[0] = s_heap_f[s_heap_n];
    s_heap_i[0] = s_heap_i[s_heap_n];
    heap_down(0);
    return true;
}

// --- Costs -------------------------------------------------------------

// Fold the two tables the game handed in into one, and apply the flags on
// top of them. The flags are not a second opinion about the costs, they
// are the game saying "this creature may not swim at all" without having
// to know that water is entry 2 of a table.
static void build_costs(graceloader_ulp_path_req_t const* req) {
    uint8_t mat[4];
    for (int m = 0; m < 4; m++) mat[m] = req->cost_mat[m];

    if ((req->flags & GRACELOADER_ULP_FLAG_ALLOW_WATER) == 0) {
        mat[GRACELOADER_ULP_MAT_WATER] = GRACELOADER_ULP_COST_IMPASSABLE;
    }

    uint8_t step[STEPS];
    for (int s = 0; s < STEPS; s++) step[s] = req->cost_step[s];
    if ((req->flags & GRACELOADER_ULP_FLAG_ALLOW_DROP) == 0) {
        step[GRACELOADER_ULP_STEP_DROP3] = GRACELOADER_ULP_COST_IMPASSABLE;
    }

    s_step_min = GRACELOADER_ULP_COST_IMPASSABLE;
    for (int m = 0; m < 4; m++) {
        for (int s = 0; s < STEPS; s++) {
            unsigned const c = (mat[m] >= GRACELOADER_ULP_COST_IMPASSABLE ||
                                step[s] >= GRACELOADER_ULP_COST_IMPASSABLE)
                                   ? GRACELOADER_ULP_COST_IMPASSABLE
                                   : (unsigned)mat[m] + (unsigned)step[s];
            s_enter[m][s] = (uint8_t)(c > GRACELOADER_ULP_COST_IMPASSABLE ? GRACELOADER_ULP_COST_IMPASSABLE : c);
        }
        if (m != GRACELOADER_ULP_MAT_SOLID && m != GRACELOADER_ULP_MAT_BLOCKED && mat[m] < s_step_min) {
            s_step_min = mat[m];
        }
    }
    // A cost table that makes every step free would turn the heuristic into
    // a constant zero, which is still correct but stops steering. 1 is the
    // cheapest thing a step can meaningfully be.
    if (s_step_min == 0 || s_step_min >= GRACELOADER_ULP_COST_IMPASSABLE) s_step_min = 1;
}

// LOWER BOUND ON WHAT IS LEFT, and the reason the search is fast rather
// than merely correct: without it this is Dijkstra and it looks at
// everything.
//
// Chebyshev distance -- the largest of the three axis gaps -- times the
// cheapest step there is. Every move the search can make changes every
// axis by at most that much, so this never overstates what is left, which
// is the whole requirement for an admissible heuristic. The obvious
// tighter one, |dx| + |dz|, would overstate it: a diagonal step covers one
// block on both axes for the price of one step.
static uint16_t heuristic(int from, int to) {
    int dx = ipos(cell_x(from) - cell_x(to));
    int dz = ipos(cell_z(from) - cell_z(to));
    int dy = ipos(cell_y(from) - cell_y(to));
    int m  = dx > dz ? dx : dz;
    if (dy > m) m = dy;
    return (uint16_t)(m * (int)s_step_min);
}

// --- The search --------------------------------------------------------

// Where a cell that is not standable should have been. A player is a body
// standing in a cell, not a cell; a mob knocked off a bank is in mid-air.
// Both arrive as a coordinate that the search cannot start or end in, and
// the honest answer is the nearest cell in that same column that is.
//
// DOWN FIRST, because that is where a body that is not standing on anything
// is going: a mob in mid-air lands on the ground under it, and the cell a
// player's feet are in is at or below the cell their position is reported as.
// Only if the column is empty below -- a mob that fell into terrain, a goal
// reported at the bottom layer of a window that starts above the ground --
// does the search look above instead.
//
// Eight lookups, twice per request. That is why this is a scan and not a
// table the game fills in: the answer is cheap to compute here and expensive
// to keep correct anywhere else, because "can a mob stand here" is a rule
// this file owns.
static int snap_to_floor(graceloader_ulp_path_req_t const* req, int i) {
    if (enterable(req, i)) return i;

    int const col = i & (COLUMNS - 1);  // z * SIDE + x, the part of the index below y
    int const y   = cell_y(i);

    for (int d = y - 1; d >= 0; d--) {
        int const c = d * COLUMNS + col;
        if (enterable(req, c)) return c;
    }
    for (int d = y + 1; d < SIDE; d++) {
        int const c = d * COLUMNS + col;
        if (enterable(req, c)) return c;
    }
    return -1;
}

void pathfind_core_solve(graceloader_ulp_path_req_t const* req, graceloader_ulp_path_res_t* res) {
    if (req == NULL || res == NULL) return;

    // The reply starts out unanswered. res_seq is the flag the HP core
    // polls, so clearing it here says "still working" for as long as the
    // search runs, and pathfind_core_publish() is the only thing that
    // turns it into an answer.
    res->res_seq   = 0;
    res->status    = GRACELOADER_ULP_PATH_IDLE;
    res->path_len  = 0;
    res->expansions = 0;
    res->generated  = 0;
    res->path_cost  = 0;
    res->cycles     = 0;

    if (req->side != SIDE) {
        res->status  = GRACELOADER_ULP_PATH_BAD_REQUEST;
        return;
    }

    build_costs(req);
    if (!s_hmask_ready) build_hmask();

    int start = GRACELOADER_ULP_PATH_IDX(req->start[0], req->start[1], req->start[2]);
    int goal  = GRACELOADER_ULP_PATH_IDX(req->goal[0], req->goal[1], req->goal[2]);
    if (start < 0 || start >= CELLS || goal < 0 || goal >= CELLS) {
        res->status  = GRACELOADER_ULP_PATH_BAD_REQUEST;
        return;
    }
    // ... and the index bounds above are not enough on their own: the index
    // wraps, so a start at x = 9 is the index of a perfectly legal cell in the
    // next row. The window is what the game and the search agreed on, so a
    // coordinate outside it is a bug in whoever built the request, and the
    // search says so rather than routing to somewhere nobody asked for.
    for (int a = 0; a < 3; a++) {
        if (req->start[a] >= SIDE || req->goal[a] >= SIDE) {
            res->status  = GRACELOADER_ULP_PATH_BAD_REQUEST;
            return;
        }
    }

    start = snap_to_floor(req, start);
    goal  = snap_to_floor(req, goal);
    if (start < 0) {
        res->status  = GRACELOADER_ULP_PATH_NO_START;
        return;
    }
    if (goal < 0) {
        res->status  = GRACELOADER_ULP_PATH_NO_GOAL;
        return;
    }

    for (int i = 0; i < CELLS; i++) {
        s_g[i]      = G_INF;
        s_closed[i] = 0;
        s_came[i]   = 0;
        s_heap_pos[i] = -1;
    }
    s_heap_n = 0;

    uint16_t const limit = req->max_expansions != 0 ? req->max_expansions : PATHFIND_CORE_MAX_EXPANSIONS;

    s_g[start] = 0;
    heap_push(heuristic(start, goal), start);

    int    status     = GRACELOADER_ULP_PATH_NOT_FOUND;
    uint16_t expansions = 0;

    while (s_heap_n > 0) {
        uint16_t f, i;
        if (!heap_pop(&f, &i)) break;
        if (s_closed[i]) continue;  // a stale push for a cell already settled
        s_closed[i] = 1;
        expansions++;

        if (i == goal) {
            status = GRACELOADER_ULP_PATH_FOUND;
            break;
        }
        if (expansions >= limit) {
            status = GRACELOADER_ULP_PATH_LIMIT;
            break;
        }

        uint8_t const hm = s_hmask[i];
        int const y      = cell_y(i);
        uint16_t const base = s_g[i];

        for (int k = 0; k < 8; k++) {
            if ((hm & (uint8_t)(1u << k)) == 0) continue;
            int const hoff = k_hoff[k];

            for (int d = 0; d < DY_COUNT; d++) {
                int const ny = y + k_dy[d];
                if (ny < 0 || ny >= SIDE) continue;

                int const n = i + hoff + k_dy[d] * COLUMNS;
                if (n < 0 || n >= CELLS) continue;
                if (s_closed[n]) continue;
                // NOT A CELL A MOB CAN WALK INTO, DON'T ROUTE THROUGH IT.
                // Without this the search is a search through air: a straight
                // line across a three-block chasm costs the same as the long
                // way round, and the mob walks off the ledge into it. Every
                // cell a route passes through is either standing on something
                // or floating in water, which is what makes "avoid perilous
                // drops" a property of the answer rather than a hope.
                if (!enterable(req, n)) continue;

                uint8_t const c = s_enter[req->occ[n] & 3u][k_step_of_dy[d]];
                if (c >= GRACELOADER_ULP_COST_IMPASSABLE) continue;

                res->generated++;
                uint16_t const ng = (uint16_t)(base + c);
                if (ng >= s_g[n]) continue;

                s_g[n]      = ng;
                s_came[n]   = (uint16_t)i;
                heap_push((uint16_t)(ng + heuristic(n, goal)), (uint16_t)n);
            }
        }
    }

    res->expansions = expansions;
    res->status     = (uint16_t)status;

    if (status != GRACELOADER_ULP_PATH_FOUND) {
        res->path_len = 0;
        return;
    }

    // WALK THE ROUTE BACKWARDS, then write it forwards. The mob wants the
    // nearest waypoint first, and came_from points the other way.
    int order[NODES];
    int n = 0;
    for (int cur = goal; cur != start && n < NODES; n++) {
        order[n] = cur;
        // came_from is only ever written for a cell the search reached from
        // another one, so this terminates; the bound is belt and braces
        // against a came_from that somehow cycles, which would otherwise be
        // a coprocessor that never answers.
        int prev = s_came[cur];
        if (prev == cur || prev < 0 || prev >= CELLS) break;
        cur = prev;
    }

    uint8_t len = 0;
    for (int i = n - 1; i >= 0; i--) {
        int const c    = order[i];
        res->path[len * 3 + 0] = (uint8_t)cell_x(c);
        res->path[len * 3 + 1] = (uint8_t)cell_y(c);
        res->path[len * 3 + 2] = (uint8_t)cell_z(c);
        len++;
    }
    res->path_len  = len;
    res->path_cost = s_g[goal];
}

void pathfind_core_publish(graceloader_ulp_path_req_t const* req, graceloader_ulp_path_res_t* res) {
    if (req == NULL || res == NULL) return;

    // The one store that makes the reply real. Everything the solver wrote
    // -- status, the waypoint list, the counters, the cycle count -- has to
    // be visible before res_seq is, and this fence is what makes "has to" a
    // promise to the compiler rather than something it happens to do.
    //
    // A compiler fence and not a memory-ordering one: LPRAM is outside every
    // cacheable range on the P4, so both cores see the same bytes in the
    // same order and there is no cache to flush. The compiler is the only
    // one allowed to reorder this, and the fence stops it.
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    res->res_seq = req->req_seq;
}
