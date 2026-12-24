/*  Slot Machine RNG
 *
 *  From: https://github.com/PokemonAutomation/
 *
 *  How it works
 *  ------------
 *  - The game uses one 32-bit linear congruential generator. On the Switch it advances twice per frame at the slot
 *    machine.
 *  - When a spin starts, a random draw decides what the spin can pay ("bias" below): nothing, cherries, one of the
 *    small wins, or 7s. The reels then slip up to 4 positions to make that happen. Reel 1 slips by a random choice
 *    among the positions that fit the bias; reels 2 and 3 follow fixed rules.
 *  - So the start frame, the reel 1 press frame and the three stops together say something about the RNG state:
 *    about 2 bits per spin. Around 25 spins are enough to single out one of the 2^32 states.
 *  - After that, every future spin's bias is known for every start frame, and the program waits up to 3 seconds for
 *    a frame that allows 7-7-7.
 *  - The game loses a frame now and then, so a skipped frame is always considered.
 */

#include <algorithm>
#include <cmath>
#include <mutex>
#include <thread>
#include "VideoGames/PokemonFRLG/Inference/PokemonFRLG_SlotMachineData.h"
#include "PokemonFRLG_SlotMachineLogic.h"
#include "PokemonFRLG_SlotMachineRng.h"

namespace PokemonAutomation{
namespace NintendoSwitch{
namespace PokemonFRLG{

using namespace SlotMachineData;
using namespace SlotMachineLogic;

namespace{

//  ---- Random number generator ----

const uint32_t RNG_MUL = 1103515245u;
const uint32_t RNG_ADD = 24691u;
const int ADVANCES_PER_FRAME = 2;
const double GAME_FPS = 60.0059;

struct Jump{
    uint32_t mul = 1;
    uint32_t add = 0;
    uint32_t operator()(uint32_t x) const{ return x * mul + add; }
};
//  Negative counts go backwards (the generator's period is 2^32).
Jump make_jump(int64_t advances){
    uint32_t n = (uint32_t)advances;
    Jump out;
    Jump step{RNG_MUL, RNG_ADD};
    for (; n != 0; n >>= 1){
        if (n & 1){
            out = Jump{out.mul * step.mul, out.add * step.mul + step.add};
        }
        step = Jump{step.mul * step.mul, step.add * step.mul + step.add};
    }
    return out;
}
inline uint32_t next(uint32_t& x){
    x = x * RNG_MUL + RNG_ADD;
    return x >> 16;
}


//  ---- Spin bias ----
//  0 = nothing, 1/2 = cherries, 3/4 = small wins, 5 = rocket, 6 = sevens.

const int BIASES = 7;
//  Upper ends of the draw (0..16383) for biases 0..5, rounded estimates from recorded spins.
const int BIAS_LIMIT[6] = {7990, 10895, 13800, 14790, 15250, 15290};
//  How far off those can be.
const int BIAS_MARGIN = 250;
//  1/2 (index 1) play the same here, and rockets (index 4..5) are too rare to matter.
const int UNSURE_LIMITS[4] = {0, 2, 3, 4};

struct BiasOption{
    int bias;
    float probability;
};
inline int bias_options(uint32_t draw, BiasOption out[2]){
    int bias = 0;
    while (bias < 6 && (int)draw >= BIAS_LIMIT[bias]){
        bias++;
    }
    for (int i : UNSURE_LIMITS){
        int distance = (int)draw - BIAS_LIMIT[i];
        if (distance > -BIAS_MARGIN && distance < BIAS_MARGIN){
            float above = (distance + BIAS_MARGIN) / (2.0f * BIAS_MARGIN);
            out[0] = BiasOption{i, 1 - above};
            out[1] = BiasOption{bias > i ? bias : (i == 4 ? 6 : i + 1), above};
            return 2;
        }
    }
    out[0] = BiasOption{bias, 1};
    return 1;
}
double bias_share(int bias){
    double hi = bias < 6 ? BIAS_LIMIT[bias] : 16384;
    double lo = bias > 0 ? BIAS_LIMIT[bias - 1] : 0;
    return (hi - lo) / 16384;
}

//  Extra draws after the bias draw: rarely (about 1 in 200) the machine enters a phase of 5 or 60 spins, which costs
//  additional draws while it lasts.
//  The chance to enter it is only roughly known, so draws from PHASE_MIN to PHASE_MAX are treated as possibly either.
const uint32_t PHASE_MIN = 60;
const uint32_t PHASE_MAX = 130;
inline bool phase_unsure(uint32_t x, int cooldown){
    uint32_t draw = next(x) & 0x3fff;
    return cooldown == 0 && draw >= PHASE_MIN && draw < PHASE_MAX;
}
inline void phase_draws(uint32_t& x, int bias, int& cooldown, uint32_t limit){
    if (cooldown == 0 && (next(x) & 0x3fff) < limit){
        cooldown = (next(x) & 1) ? 5 : 60;
    }
    if (cooldown != 0){
        if (bias == 0 && (next(x) & 0x3fff) < 11469){
            cooldown = (next(x) & 1) ? 5 : 60;
        }
        cooldown--;
    }
}


//  ---- Reel rules ----

const int LINE[5][3] = {{0, 3, 6}, {1, 4, 7}, {2, 5, 8}, {0, 4, 8}, {2, 4, 6}};
const int CHERRY = 4;

//  Is `icon` part of what this bias pays?
inline bool fits(int bias, int icon){
    switch (bias){
    case 0:         return icon != CHERRY;
    case 1: case 2: return icon == CHERRY;
    case 3:         return icon == 5 || icon == 6;
    case 4:         return icon == 2 || icon == 3;
    case 5:         return icon == 1;
    default:        return icon == 0;
    }
}
inline int icon_at(int reel, int position){
    return REELS[reel][wrap21(position)];
}

//  Slips reel 1 chooses from (uniformly) when pressed at `position`.
std::vector<int> reel1_slips(int position, int bias){
    std::vector<int> out;
    if (bias == 0){
        for (int slip = 0; slip < 5; slip++){
            bool cherry = false;
            for (int row = 1; row <= 3; row++){
                cherry |= icon_at(0, position - slip + row) == CHERRY;
            }
            if (!cherry){
                out.push_back(slip);
            }
        }
    }else{
        bool visible = false;
        for (int row = 1; row <= 3; row++){
            visible |= fits(bias, icon_at(0, position + row));
        }
        if (visible){
            out.push_back(0);
        }
        for (int slip = 1; slip < 5; slip++){
            if (fits(bias, icon_at(0, position - slip + 1))){
                out.push_back(slip);
            }
        }
    }
    if (out.empty()){
        out = {0, 1, 2, 3, 4};
    }
    return out;
}

struct Window{
    int icon[9];
    Window(int stop1, int stop2, int stop3){
        const int stop[3] = {stop1, stop2, stop3};
        for (int r = 0; r < 3; r++){
            for (int row = 0; row < 3; row++){
                icon[r * 3 + row] = icon_at(r, stop[r] + 1 + row);
            }
        }
    }
    bool cherry1() const{
        return icon[0] == CHERRY || icon[1] == CHERRY || icon[2] == CHERRY;
    }
};

//  Does reel 2 accept this position?
bool reel2_accepts(int stop1, int position, int bias){
    Window w(stop1, position, 0);
    bool pair = false;
    bool fitting_pair = false;
    for (const auto& line : LINE){
        if (w.icon[line[0]] == w.icon[line[1]]){
            pair = true;
            fitting_pair |= fits(bias, w.icon[line[0]]);
        }
    }
    switch (bias){
    case 0:     return !w.cherry1() && pair;
    case 1:     return !pair && w.cherry1();
    default:    return fitting_pair;
    }
}
//  Does reel 3 accept this position?
bool reel3_accepts(int stop1, int stop2, int position, int bias){
    Window w(stop1, stop2, position);
    bool triple = false;
    bool fitting_triple = false;
    bool cherry_pair = false;
    for (const auto& line : LINE){
        int a = w.icon[line[0]];
        int b = w.icon[line[1]];
        cherry_pair |= a == CHERRY && b == CHERRY;
        if (a == b && b == w.icon[line[2]]){
            triple = true;
            fitting_triple |= fits(bias, a);
        }
    }
    switch (bias){
    case 0:     return !w.cherry1() && !triple;
    case 1:     return !cherry_pair && w.cherry1();
    case 2:     return cherry_pair;
    default:    return fitting_triple;
    }
}
int reel2_stop(int stop1, int position, int bias){
    for (int slip = 0; slip < 5; slip++){
        if (reel2_accepts(stop1, wrap21(position - slip), bias)){
            return wrap21(position - slip);
        }
    }
    return wrap21(position - (bias >= 5 ? 4 : 0));
}
int reel3_stop(int stop1, int stop2, int position, int bias){
    for (int slip = 0; slip < 5; slip++){
        if (reel3_accepts(stop1, stop2, wrap21(position - slip), bias)){
            return wrap21(position - slip);
        }
    }
    return wrap21(position - (bias >= 5 ? 4 : 0));
}
//  Position reel 1 would stop at (before slipping) when pressed in this state.
inline int pressed_position(int state){
    return wrap21(state_wrap(state + 2) / 3 - (state_wrap(state) % 3 == 0 ? 0 : 1));
}

//  Chance of 7-7-7 for each bias with the program's own stop policy.
std::array<double, BIASES> jackpot_chances(){
    std::array<double, BIASES> out{};
    for (int bias = 0; bias < BIASES; bias++){
        std::vector<int> slips = reel1_slips(POLICY_N0, bias);
        int jackpots = 0;
        for (int slip : slips){
            int stop[3];
            stop[0] = wrap21(POLICY_N0 - slip);
            stop[1] = reel2_stop(stop[0], POLICY_N1[stop[0]], bias);
            stop[2] = reel3_stop(stop[0], stop[1], POLICY_N2[stop[0]][stop[1]], bias);
            jackpots += slot_payout(stop) >= 300;
        }
        out[bias] = (double)jackpots / slips.size();
    }
    return out;
}


//  ---- Tuning ----

const size_t FIRST_TRY = 20;            //  Spins before the first attempt.
const size_t FULL_SEARCH = 28;          //  Spins before the slow full search is worth it.
const size_t MAX_WINDOW = 36;           //  Most recent spins used by a search.
const double ACCEPT_SCORE = 39;         //  log2 likelihood ratio. Wrong states reach about 36.
const double LOST_FRAME_SECONDS = 117;   //  The game loses a frame about this often.
const float NO_EXPLANATION = 0.004f;    //  Likelihood left for spins that a state doesn't explain.
//  Press frame relative to the intended one: -2..+2. Almost always one of two neighboring frames: the intended one and
//  the one before or after. Which one depends on the setup (the offset calibration can't tell them apart).
const double PRESS_ERROR[2][5] = {
    {0.02, 0.38, 0.56, 0.02, 0.02},     //  on time or early
    {0.02, 0.02, 0.56, 0.38, 0.02},     //  on time or late
};
//  The calibrated offset aims at the middle of the frame range; this is the measured remainder.
const double PRESS_LEAD_FRAMES = 0.4;


struct Hit{
    double score;
    uint32_t rng;
    int cooldown;
};

//  A pending rocket or sevens carries over to the next spin until it pays. Seeing it again is no new evidence, so rescale
//  the likelihoods to what a random state would give after the previous spins. (Otherwise repeats would inflate scores.)
//  Also marks the spins that probably started with such a carried over bias.
void rescale_carried(std::vector<SlotRngTracker::Evidence>& evidence){
    double carried[BIASES] = {};    //  Chance that this bias is pending when the spin starts.
    for (SlotRngTracker::Evidence& e : evidence){
        double fresh = 1;
        for (double p : carried){
            fresh -= p;
        }
        e.carried = fresh < 0.5;
        double after[BIASES] = {};
        double total = 0;
        for (int bias = 0; bias < BIASES; bias++){
            double match = 0;
            for (int j = 0; j < 5; j++){
                int matches = 0;
                for (int mask = e.mask[bias][j]; mask != 0; mask &= mask - 1){
                    matches++;
                }
                match += (double)e.weight[bias][j] * matches / e.choices[bias][j];
            }
            after[bias] = (carried[bias] + fresh * bias_share(bias)) * (match + NO_EXPLANATION);
            total += after[bias];
        }
        for (int bias = 0; bias < BIASES; bias++){
            for (int j = 0; j < 5; j++){
                e.weight[bias][j] = (float)(e.weight[bias][j] / total);
            }
            carried[bias] = bias >= 5 && !e.win ? after[bias] / total : 0;
        }
    }
}

//  Frames lost during a gap between two spins: either `frames` or one more.
struct LostFrames{
    int frames;
    double one_more;
};
LostFrames lost_frames(int64_t gap_frames){
    const double expected = std::max(0.0, gap_frames / GAME_FPS / LOST_FRAME_SECONDS);
    const int whole = (int)expected;
    return LostFrames{whole, std::min(std::max(expected - whole, 0.06), 0.94)};
}

//  Precomputed per-spin data for the searches.
struct SearchSpin{
    const SlotRngTracker::Evidence* e;
    Jump to_press[5];
    Jump forward, forward_lost;
    Jump back, back_lost;
    float lost_after = 0;       //  Chance of `forward_lost` / of the next spin's `back_lost`.
    float lost_before = 0;

    float likelihood(int bias, uint32_t rng) const{
        float sum = NO_EXPLANATION;
        for (int j = 0; j < 5; j++){
            if (e->weight[bias][j] == 0){
                continue;
            }
            uint32_t x = to_press[j](rng);
            if ((e->mask[bias][j] >> (next(x) % e->choices[bias][j])) & 1){
                sum += e->weight[bias][j];
            }
        }
        return sum;
    }
};
std::vector<SearchSpin> make_search(const std::vector<SlotRngTracker::Evidence>& evidence){
    std::vector<SearchSpin> out(evidence.size());
    for (size_t i = 0; i < evidence.size(); i++){
        out[i].e = &evidence[i];
        for (int j = 0; j < 5; j++){
            out[i].to_press[j] = make_jump((int64_t)ADVANCES_PER_FRAME * (evidence[i].first_press + j));
        }
        if (i + 1 < evidence.size()){
            const int64_t gap = evidence[i + 1].frame - evidence[i].frame;
            const LostFrames lost = lost_frames(gap);
            const int64_t advances = ADVANCES_PER_FRAME * (gap - lost.frames);
            out[i].lost_after = out[i + 1].lost_before = (float)lost.one_more;
            out[i].forward = make_jump(advances);
            out[i].forward_lost = make_jump(advances - ADVANCES_PER_FRAME);
            //  Backwards also over the previous spin's three draws (bias, phase, reel 1).
            out[i + 1].back = make_jump(-(advances + 3));
            out[i + 1].back_lost = make_jump(-(advances - ADVANCES_PER_FRAME + 3));
        }
    }
    return out;
}

//  Runs work(0..blocks-1) on all but one CPU thread and merges the hits.
template <typename Work>
std::vector<Hit> run_parallel(uint32_t blocks, const std::atomic<bool>& cancel, const Work& work){
    std::atomic<uint32_t> next_block(0);
    std::vector<Hit> all;
    std::mutex lock;
    std::vector<std::thread> threads;
    size_t count = std::max<size_t>(2, std::thread::hardware_concurrency()) - 1;
    for (size_t t = 0; t < count; t++){
        threads.emplace_back([&]{
            std::vector<Hit> hits;
            while (!cancel){
                uint32_t block = next_block++;
                if (block >= blocks){
                    break;
                }
                work(block, hits);
            }
            std::lock_guard<std::mutex> lg(lock);
            all.insert(all.end(), hits.begin(), hits.end());
        });
    }
    for (std::thread& thread : threads){
        thread.join();
    }
    return all;
}
void keep_best(std::vector<Hit>& hits, Hit& best){
    for (const Hit& hit : hits){
        if (hit.score > best.score){
            best = hit;
        }
    }
    hits.clear();
}


//  A path through the watched spins during a search.
struct Path{
    uint32_t rng;
    float likelihood;
    int spin;
    int cooldown;
    int bias;
};
const int STACK = 96;

//  Continue one path by one spin. `x`: state right after the bias draw. Calls next_path(state after the spin's
//  draws, likelihood, cooldown, bias) for every possibility that is still likely enough.
template <typename Next>
inline void play_spin(const SearchSpin& spin, const Path& path, uint32_t x, float cut, const Next& next_path){
    BiasOption options[2];
    int count = 1;
    if (path.bias < 5){
        count = bias_options(x >> 18, options);
    }else{
        options[0] = BiasOption{path.bias, 1};      //  Rockets and sevens stay until they pay.
    }
    for (int i = 0; i < count; i++){
        const int variants = path.bias < 5 && phase_unsure(x, path.cooldown) ? 2 : 1;
        for (int v = 0; v < variants; v++){
            uint32_t y = x;
            int cooldown = path.cooldown;
            if (path.bias < 5){
                phase_draws(y, options[i].bias, cooldown, v == 0 ? PHASE_MIN : PHASE_MAX);
            }
            float likelihood = path.likelihood * options[i].probability / variants *
                spin.likelihood(options[i].bias, y);
            if (likelihood < cut){
                continue;
            }
            next(y);    //  Reel 1's draw.
            next_path(y, likelihood, cooldown, spin.e->win ? 0 : options[i].bias);
        }
    }
}

//  Full search: every state at the first spin.
Hit full_search(const std::vector<SearchSpin>& spins, int cooldown, const std::atomic<bool>& cancel){
    const float cut = std::exp2(-5.0f);
    const int last = (int)spins.size() - 1;
    std::vector<Hit> found = run_parallel(4096, cancel, [&](uint32_t block, std::vector<Hit>& hits){
        Path stack[STACK];
        Hit best{0, 0, 0};
        for (uint32_t k = 0; k < (1u << 20); k++){
            const uint32_t start = (block << 20) | k;
            int size = 0;
            stack[size++] = Path{start, 1, 0, cooldown, 0};
            while (size > 0){
                const Path path = stack[--size];
                const SearchSpin& spin = spins[path.spin];
                uint32_t x = path.rng;
                next(x);
                play_spin(spin, path, x, cut, [&](uint32_t y, float likelihood, int cd, int bias){
                    if (path.spin == last){
                        if (likelihood > best.score){
                            best = Hit{likelihood, start, cooldown};
                        }
                        return;
                    }
                    if (likelihood * spin.lost_after >= cut && size < STACK - 1){
                        stack[size++] = Path{spin.forward_lost(y), likelihood * spin.lost_after, path.spin + 1, cd, bias};
                    }
                    if (size < STACK){
                        stack[size++] = Path{spin.forward(y), likelihood * (1 - spin.lost_after), path.spin + 1, cd, bias};
                    }
                });
            }
        }
        if (best.score > 0){
            hits.push_back(best);
        }
    });
    Hit best{0, 0, 0};
    keep_best(found, best);
    best.score = best.score > 0 ? std::log2(best.score) : 0;
    return best;
}

//  Fast search: start from a spin whose bias is rare, so only a few percent of all states are possible there. Then
//  extend forwards and backwards. Assumes no special phase before that spin. `rank`: 0 = rarest spin, 1 = next, ...
Hit fast_search(const std::vector<SearchSpin>& spins, size_t rank, const std::atomic<bool>& cancel){
    const float cut = std::exp2(-6.0f);
    const int last = (int)spins.size() - 1;
    std::vector<std::pair<double, int>> anchors;
    auto possible = [&](int spin, int bias){
        const SlotRngTracker::Evidence& e = *spins[spin].e;
        for (int j = 0; j < 5; j++){
            if (e.mask[bias][j] != 0 && e.weight[bias][j] > 0.3f){
                return true;
            }
        }
        return false;
    };
    for (int i = 0; i + 8 <= (int)spins.size(); i++){
        double share = 0;
        for (int bias = 0; bias < BIASES; bias++){
            share += possible(i, bias) ? bias_share(bias) : 0;
        }
        //  Next to carried over biases, too many states would survive for a fast search.
        if (share > 0 && !spins[i].e->carried && !spins[i + 1].e->carried){
            anchors.emplace_back(share, i);
        }
    }
    std::sort(anchors.begin(), anchors.end());
    if (rank >= anchors.size() || anchors[rank].first > 0.09){
        return Hit{0, 0, 0};
    }
    const int anchor = anchors[rank].second;

    std::vector<uint32_t> tops;     //  Possible upper halves of the state after the anchor's bias draw.
    for (uint32_t top = 0; top < 65536; top++){
        BiasOption options[2];
        int count = bias_options(top >> 2, options);
        bool ok = false;
        for (int i = 0; i < count; i++){
            ok |= possible(anchor, options[i].bias);
        }
        if (ok){
            tops.push_back(top);
        }
    }

    const Jump one_back = make_jump(-1);
    std::vector<Hit> found = run_parallel((uint32_t)tops.size(), cancel, [&](uint32_t block, std::vector<Hit>& hits){
        Path stack[STACK];
        Hit best_hit{0, 0, 0};
        for (uint32_t low = 0; low < 65536; low++){
            const uint32_t drawn = (tops[block] << 16) | low;
            float best = 0;
            int size = 0;
            //  Forwards. Path states are right after the bias draw.
            stack[size++] = Path{drawn, 1, anchor, 0, 0};
            while (size > 0){
                const Path path = stack[--size];
                const SearchSpin& spin = spins[path.spin];
                play_spin(spin, path, path.rng, cut, [&](uint32_t y, float likelihood, int cd, int bias){
                    if (path.spin == last){
                        best = std::max(best, likelihood);
                        return;
                    }
                    if (likelihood * spin.lost_after >= cut && size < STACK - 1){
                        uint32_t z = spin.forward_lost(y);
                        next(z);
                        stack[size++] = Path{z, likelihood * spin.lost_after, path.spin + 1, cd, bias};
                    }
                    if (size < STACK){
                        uint32_t z = spin.forward(y);
                        next(z);
                        stack[size++] = Path{z, likelihood * (1 - spin.lost_after), path.spin + 1, cd, bias};
                    }
                });
            }
            if (best < 64){
                continue;
            }
            //  Backwards. Path states are right before the bias draw.
            const float back_cut = best * cut;
            stack[size++] = Path{one_back(drawn), best, anchor, 0, 0};
            while (size > 0){
                const Path path = stack[--size];
                if (path.spin == 0){
                    if (path.likelihood > best_hit.score){
                        best_hit = Hit{path.likelihood, path.rng, 0};
                    }
                    continue;
                }
                for (int lost = 0; lost < 2; lost++){
                    const uint32_t before = (lost ? spins[path.spin].back_lost : spins[path.spin].back)(path.rng);
                    const float prior = path.likelihood * (lost ? spins[path.spin].lost_before : 1 - spins[path.spin].lost_before);
                    uint32_t x = before;
                    BiasOption options[2];
                    int count = bias_options(next(x) >> 2, options);
                    next(x);
                    for (int i = 0; i < count; i++){
                        float likelihood = prior * options[i].probability *
                            spins[path.spin - 1].likelihood(options[i].bias, x);
                        if (likelihood >= back_cut && size < STACK){
                            stack[size++] = Path{before, likelihood, path.spin - 1, 0, 0};
                        }
                    }
                }
            }
        }
        if (best_hit.score > 0){
            hits.push_back(best_hit);
        }
    });
    Hit best{0, 0, 0};
    keep_best(found, best);
    best.score = best.score > 0 ? std::log2(best.score) : 0;
    return best;
}

}   //  anonymous namespace



SlotRngTracker::SlotRngTracker(bool fresh)
    : m_fresh(fresh)
    , m_next_try(FIRST_TRY)
{}
void SlotRngTracker::reset(){
    m_fresh = false;
    m_next_try = FIRST_TRY;
    m_spins.clear();
    m_beam.clear();
    m_recent.clear();
    m_planned_frame = -1;
}
bool SlotRngTracker::ready_to_solve() const{
    return !locked() && m_spins.size() >= m_next_try;
}


SlotRngTracker::Evidence SlotRngTracker::make_evidence(
    const Spin& spin, double offset_ms, bool late_presses
) const{
    const SlotRngObservation& s = spin.seen;
    Evidence e;
    e.frame = spin.frame;
    e.win = s.payout > 0;

    //  The game sees a press -offset after it was sent.
    const double press_frame =
        (s.press1_time - s.start_time - offset_ms / 1000) * GAME_FPS - PRESS_LEAD_FRAMES;
    e.first_press = (int)std::lround(press_frame) - 2;

    //  Reels 2 and 3: chance of having been pressed this many positions off target. Presses sent while the offset was
    //  still being calibrated were off by a known number of frames; the aimed frame is the middle one of three.
    const double late = s.aim_frames + (s.offset_ms - offset_ms) / 1000 * GAME_FPS;
    const double FLOOR[5] = {0.005, 0.02, 0, 0.02, 0.005};
    double slip[11] = {};
    for (int d = -2; d <= 2; d++){
        slip[d + 5] += FLOOR[d + 2];
    }
    for (int error = -1; error <= 1; error++){
        int positions = -(int)std::floor((late + error * 0.9 + 1.5) / 3);
        if (std::abs(positions) <= 5){
            slip[positions + 5] += 0.95 / 3;
        }
    }

    double average = 0;
    for (int bias = 0; bias < BIASES; bias++){
        double p2 = 0;
        double p3 = 0;
        for (int d = -5; d <= 5; d++){
            if (slip[d + 5] == 0){
                continue;
            }
            p2 += reel2_stop(s.stop[0], wrap21(s.target[1] + d), bias) == s.stop[1] ? slip[d + 5] : 0;
            p3 += reel3_stop(s.stop[0], s.stop[1], wrap21(s.target[2] + d), bias) == s.stop[2] ? slip[d + 5] : 0;
        }
        for (int j = 0; j < 5; j++){
            const int position = pressed_position(s.rest1 - (e.first_press + j));
            const std::vector<int> slips = reel1_slips(position, bias);
            int mask = 0;
            int matches = 0;
            for (size_t i = 0; i < slips.size(); i++){
                if (wrap21(position - slips[i]) == s.stop[0]){
                    mask |= 1 << i;
                    matches++;
                }
            }
            const double weight = PRESS_ERROR[late_presses][j] * p2 * p3;
            e.choices[bias][j] = (int)slips.size();
            e.mask[bias][j] = mask;
            e.weight[bias][j] = (float)weight;
            average += bias_share(bias) * matches / slips.size() * weight;
        }
    }
    //  Relative to a random state. A spin that fits nothing (press far off, e.g. while calibrating) says nothing.
    if (average < 1e-4){
        for (int bias = 0; bias < BIASES; bias++){
            for (int j = 0; j < 5; j++){
                e.choices[bias][j] = 1;
                e.mask[bias][j] = 1;
                e.weight[bias][j] = 0.2f;
            }
        }
        return e;
    }
    for (int bias = 0; bias < BIASES; bias++){
        for (int j = 0; j < 5; j++){
            e.weight[bias][j] = (float)(e.weight[bias][j] / average);
        }
    }
    return e;
}


double SlotRngTracker::advance(const Evidence& e, int64_t frames, bool first){
    struct Skew{ int frames; double probability; };
    const LostFrames lost = lost_frames(frames);
    const Skew SKEWS[4] = {
        {-lost.frames, 0.99 * (1 - lost.one_more)},
        {-lost.frames - 1, 0.99 * lost.one_more},
        {-lost.frames + 1, 0.005},
        {-lost.frames - 2, 0.005},
    };

    std::vector<SlotRngTracker::Evidence> one(1, e);
    const std::vector<SearchSpin> spin = make_search(one);
    std::map<State, double> merged;
    double total = 0;
    for (const Skew& skew : SKEWS){
        if (first && &skew != &SKEWS[0]){
            continue;
        }
        const Jump jump = first ? Jump() : make_jump(ADVANCES_PER_FRAME * (frames + skew.frames));
        for (const auto& item : m_beam){
            uint32_t x = jump(item.second.rng);
            next(x);
            Path path{x, 1, 0, item.second.cooldown, item.second.bias};
            play_spin(spin[0], path, x, 0, [&](uint32_t y, float likelihood, int cooldown, int bias){
                double p = item.first * (first ? 1 : skew.probability) * likelihood;
                merged[State{y, bias, cooldown}] += p;
                total += p;
            });
        }
    }
    m_beam.clear();
    if (total <= 0){
        return -100;
    }
    for (const auto& item : merged){
        m_beam.emplace_back(item.second / total, item.first);
    }
    std::sort(m_beam.begin(), m_beam.end(), [](const auto& a, const auto& b){ return a.first > b.first; });
    if (m_beam.size() > 400){
        m_beam.resize(400);
    }
    return std::log2(total);
}


bool SlotRngTracker::observe(const SlotRngObservation& seen, double offset_ms){
    Spin spin{seen, 0};
    int64_t frames = 0;
    if (!m_spins.empty()){
        frames = std::llround((seen.start_time - m_spins.back().seen.start_time) * GAME_FPS);
        spin.frame = m_spins.back().frame + frames;
    }
    m_spins.push_back(spin);
    if (!locked()){
        return true;
    }
    if (m_planned_frame >= 0){
        int error = (int)(spin.frame - m_planned_frame);
        if (std::abs(error) <= 2){
            m_start_errors[error] += 1;
        }
        m_planned_frame = -1;
    }
    m_recent.push_back(advance(make_evidence(spin, offset_ms, m_late_presses), frames, false));
    if (m_recent.size() > 6){
        m_recent.erase(m_recent.begin());
    }
    double sum = 0;
    for (double x : m_recent){
        sum += x;
    }
    if (m_beam.empty() || (m_recent.size() == 6 && sum < -14)){
        m_beam.clear();
        m_recent.clear();
        m_next_try = m_spins.size() + 12;
        return false;
    }
    return true;
}


bool SlotRngTracker::solve(double offset_ms, const std::atomic<bool>& cancel, std::string& report){
    const size_t count = m_spins.size();
    const size_t first = count > MAX_WINDOW ? count - MAX_WINDOW : 0;
    //  Both press patterns, the last successful one first.
    const bool order[2] = {m_late_presses, !m_late_presses};
    std::vector<Evidence> evidence[2];
    std::vector<SearchSpin> spins[2];
    for (int p = 0; p < 2; p++){
        for (size_t i = first; i < count; i++){
            evidence[p].push_back(make_evidence(m_spins[i], offset_ms, order[p]));
        }
        rescale_carried(evidence[p]);
        spins[p] = make_search(evidence[p]);
    }
    const bool known_start = first == 0 && m_fresh;

    Hit best{0, 0, 0};
    int pattern = 0;
    auto consider = [&](const Hit& hit, int p){
        if (hit.score > best.score){
            best = hit;
            pattern = p;
        }
        return best.score >= ACCEPT_SCORE;
    };
    bool done = false;
    size_t ranks = count < FIRST_TRY + 3 ? 1 : count < FIRST_TRY + 6 ? 2 : 3;
    for (size_t rank = 0; rank < ranks && !done && !cancel; rank++){
        for (int p = 0; p < 2 && !done && !cancel; p++){
            done = consider(fast_search(spins[p], rank, cancel), p);
        }
    }
    for (int p = 0; p < 2 && !done && count >= FULL_SEARCH && !cancel; p++){
        done = consider(full_search(spins[p], 0, cancel), p);
        if (!done && !known_start && !cancel){
            done = consider(full_search(spins[p], 30, cancel), p);
        }
    }
    report = "score " + std::to_string((int)best.score) + " (needs " + std::to_string((int)ACCEPT_SCORE) + ")";
    if (!done || cancel){
        m_next_try = count + (count < FIRST_TRY + 6 ? 3 : count < FULL_SEARCH ? 2 : 4);
        return false;
    }

    //  Replay the spins to get every candidate for the current state.
    m_beam.assign(1, {1.0, State{best.rng, 0, best.cooldown}});
    m_recent.clear();
    m_late_presses = order[pattern];
    const std::vector<Evidence>& e = evidence[pattern];
    for (size_t i = 0; i < e.size() && !m_beam.empty(); i++){
        advance(e[i], i == 0 ? 0 : e[i].frame - e[i - 1].frame, i == 0);
    }
    return locked();
}


SlotRngPlan SlotRngTracker::plan(double now) const{
    static const std::array<double, BIASES> JACKPOT = jackpot_chances();
    const int SEARCH_FRAMES = 180;
    const int EDGE = 3;

    //  Typical time from sending the bet to the reels starting.
    std::vector<double> latencies;
    for (const Spin& spin : m_spins){
        latencies.push_back(spin.seen.start_time - spin.seen.bet_time);
    }
    std::nth_element(latencies.begin(), latencies.begin() + latencies.size() / 2, latencies.end());
    const double latency = latencies[latencies.size() / 2];

    const double last_start = m_spins.back().seen.start_time;
    const int64_t first = (int64_t)std::ceil((now + 0.35 + latency - last_start) * GAME_FPS);
    const LostFrames lost = lost_frames(first);

    //  Jackpot chance of a spin starting exactly on frame `first - EDGE + i`.
    std::vector<double> chance(SEARCH_FRAMES + 2 * EDGE + 1, 0.0);
    double total = 0;
    const size_t candidates = std::min<size_t>(m_beam.size(), 40);
    for (size_t c = 0; c < candidates; c++){
        total += m_beam[c].first;
    }
    const Jump frame_step = make_jump(ADVANCES_PER_FRAME);
    for (size_t c = 0; c < candidates; c++){
        const State& state = m_beam[c].second;
        for (int k = 0; k < 2; k++){
            const double weight = m_beam[c].first / total * (k ? lost.one_more : 1 - lost.one_more);
            uint32_t x = make_jump(ADVANCES_PER_FRAME * (first - EDGE - lost.frames - k))(state.rng);
            for (double& p : chance){
                if (state.bias >= 5){
                    p += weight * JACKPOT[state.bias];
                }else{
                    uint32_t y = x;
                    BiasOption options[2];
                    int count = bias_options(next(y) >> 2, options);
                    for (int i = 0; i < count; i++){
                        p += weight * options[i].probability * JACKPOT[options[i].bias];
                    }
                }
                x = frame_step(x);
            }
        }
    }

    //  The start can be a frame early or late, so prefer frames whose neighbors are good too.
    double error[5] = {0.2, 1.5, 5, 1.5, 0.2};
    double errors = 0;
    for (int d = -2; d <= 2; d++){
        auto iter = m_start_errors.find(d);
        error[d + 2] += iter == m_start_errors.end() ? 0 : iter->second;
        errors += error[d + 2];
    }
    double best_value = -1e9;
    double best_chance = 0;
    int best = 0;
    for (int i = 0; i < SEARCH_FRAMES; i++){
        double p = 0;
        for (int d = -2; d <= 2; d++){
            p += error[d + 2] / errors * chance[i + EDGE + d];
        }
        double value = p - 0.0006 * i;      //  Slightly prefer not to wait.
        if (value > best_value){
            best_value = value;
            best_chance = p;
            best = i;
        }
    }
    m_planned_frame = m_spins.back().frame + first + best;
    return SlotRngPlan{last_start + (first + best) / GAME_FPS - latency, best_chance};
}


}
}
}
