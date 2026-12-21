# Slot Machine Farmer (FRLG, LeafGreen) - notes

Farms coins at the Celadon Game Corner slot machines by timing reel presses from the video feed.
Written with Claude Code; tested on a Switch 2 (LeafGreen, English) with an ESP32-S3 controller and a 1080p capture card.

## What to expect: misses are normal
- Not every spin is a jackpot. About half of all spins can't be won with any timing, so losing spins and
  losing streaks are expected, not a timing problem.
- About 40% of spins are 7-7-7 jackpots (308 coins each for a 3-coin bet), so it comes out well ahead on
  average: about +125 coins per spin.
- From almost no coins to the 9,999 cap takes about 12 minutes.
- The log reports any presses that land off target; occasional ones during the first ~20 spins are the
  timing calibration.

## Why it works
This is our understanding of the game's slot logic, from studying how the machine behaves; the percentages are
approximate.
- When a spin starts, the machine secretly decides what kind of result it will allow (nothing, cherries,
  Magnemite/Shellder, Pikachu/Psyduck, Rocket or 7). The reels then nudge themselves to produce or avoid that result.
- For the cherry and Magnemite/Shellder outcomes (roughly 40% of spins), the game doesn't stop reels 2 and 3 from
  lining up 7s, so they stop exactly where they're pressed. Aiming all three reels at 7s turns those spins into
  7-7-7 jackpots (300 coins + line wins at bet 3).
- A 7 outcome stays pending until it's won, so those spins are also always won.
- Roughly half of all spins can't be won with any timing; they just cost the 3-coin bet. In practice about 40%
  of spins end up as jackpots.
- The program can't see the hidden outcome. It uses a fixed press policy (where to stop reel 1, then reels 2 and 3
  depending on where the earlier reels landed) that maximises the expected payout, solved offline.

## How it plays
- Bets 3 with Down (R doesn't bet when the Button Mode is HELP), which starts the spin.
- Reads the reels from the screen: each reel state lies on an 8x8 GBA-pixel grid, so the reader compares cell
  colours against per-icon signatures. Reel 1 is never ambiguous; reels 2 and 3 are resolved by tracking.
- Fits the reel timeline (game frames vs. video timestamps) from about 0.75 s of reel-1 readings, then schedules
  each press for the middle of the 3-frame window that stops the reel on its target.
- Press Offset (default -100 ms) absorbs capture + controller + game latency. Auto-calibration measures it from
  where reel 2 stops and saves it back to the setting.
- The game runs at about 60.0 fps on Switch (59.7275 on GBA hardware); the program measures it during the run.

## Results (Switch 2)
- 80 -> 9,999 coins in about 12 minutes (79 spins, 33 jackpots). After warm-up, reel 2 stopped on target 56/59.
- Reel reader checked against 186 saved real-capture frames: 186/186 correct.

## Limits
- LeafGreen only (FireRed's reel graphics differ; signatures would need capturing).
- Start in front of a machine, at the bet prompt, with at least 3 coins. Never saves the game.
