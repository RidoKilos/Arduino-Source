/*  Slot Machine RNG
 *
 *  From: https://github.com/PokemonAutomation/
 *
 *  Works out the game's random number state from watched slot machine spins, follows it, and picks the frame to
 *  start the next spin on so that it can be a jackpot. Pure C++ (no Qt / framework dependencies).
 *
 *  The odds used here are rounded estimates from recorded spins. They don't have to be exact: a spin that falls
 *  close to a boundary between two kinds of spin is treated as possibly either.
 */

#ifndef PokemonAutomation_PokemonFRLG_SlotMachineRng_H
#define PokemonAutomation_PokemonFRLG_SlotMachineRng_H

#include <stdint.h>
#include <array>
#include <atomic>
#include <map>
#include <string>
#include <vector>

namespace PokemonAutomation{
namespace NintendoSwitch{
namespace PokemonFRLG{


//  What was seen of one spin. Times are in seconds on one steady clock.
struct SlotRngObservation{
    double start_time;      //  When the reels started (phase fit t0).
    double press1_time;     //  When the reel 1 stop press was scheduled (press offset included).
    double bet_time;        //  When the bet that started the spin was sent.
    int rest1;              //  Reel 1 state (0..62) before the spin.
    int target[3];
    int stop[3];
    int payout;
    double offset_ms;       //  Press offset used for this spin.
    int aim_frames;         //  Pressed this many frames late on purpose (calibration).
};

struct SlotRngPlan{
    double bet_time;            //  When to send the bet that starts the spin.
    double jackpot_chance;      //  Predicted, 0..1.
};


class SlotRngTracker{
public:
    //  `fresh`: the player just sat down at the machine (some hidden values are then known).
    explicit SlotRngTracker(bool fresh = true);

    size_t spins() const{ return m_spins.size(); }
    bool locked() const{ return !m_beam.empty(); }

    //  True if there are enough new spins for another attempt at solve().
    bool ready_to_solve() const;

    //  Search for the RNG state. Takes seconds to minutes on all but one CPU thread. Returns true if found.
    //  `offset_ms`: the calibrated press offset. Set `cancel` from another thread to abort.
    bool solve(double offset_ms, const std::atomic<bool>& cancel, std::string& report);

    //  Report each spin, in order. Returns false if this spin made the tracker lose the state.
    bool observe(const SlotRngObservation& spin, double offset_ms);

    //  Requires locked(). Best start for the next spin, sent at `now` or later.
    SlotRngPlan plan(double now) const;

    //  A spin was not seen completely: start over.
    void reset();

public:
    struct Spin{
        SlotRngObservation seen;
        int64_t frame;          //  Start frame, counted from the first spin.
    };
    //  For each bias and possible press frame: which reel 1 random draws explain the spin, and how well.
    struct Evidence{
        int64_t frame;
        bool win;
        bool carried = false;   //  Probably started with a pending rocket or sevens.
        int first_press;        //  Press frame of index 0.
        int choices[7][5];
        int mask[7][5];
        float weight[7][5];
    };
    struct State{
        uint32_t rng;
        int bias;
        int cooldown;
        bool operator<(const State& x) const{
            return rng != x.rng ? rng < x.rng : bias != x.bias ? bias < x.bias : cooldown < x.cooldown;
        }
    };

private:
    Evidence make_evidence(const Spin& spin, double offset_ms, bool late_presses) const;
    //  Advance all candidates by one spin. Returns the log2 evidence of the spin.
    double advance(const Evidence& e, int64_t frames, bool first);

private:
    bool m_fresh;
    bool m_late_presses = false;    //  Reel 1 presses tend to be a frame late rather than early.
    size_t m_next_try;
    std::vector<Spin> m_spins;
    std::vector<std::pair<double, State>> m_beam;   //  Most likely first. State: right after the last spin's draws.
    std::vector<double> m_recent;
    std::map<int, double> m_start_errors;           //  Planned start frame vs. actual, in frames.
    mutable int64_t m_planned_frame = -1;
};


}
}
}
#endif
