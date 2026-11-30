<img width="784" height="785" alt="att cVcrR3cyWHLJ6r7-anxF5zfHX6kRp4a5wAO5zLFL3I8" src="https://github.com/user-attachments/assets/a3ee3793-f967-446e-9b90-1f2470ed0fef" />


[![License](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Release](https://img.shields.io/github/v/release/kryzelmolera7-sys/Berserker-official-chess-engine?logo=github&color=097BBC)](https://github.com/kryzelmolera7-sys/Berserker-official-chess-engine/releases/latest)
[![Version](https://img.shields.io/badge/version-v0.9.0-brightgreen)](https://github.com/kryzelmolera7-sys/Berserker-official-chess-engine/releases/tag/v0.9.0)
[![NNUE](https://img.shields.io/badge/NNUE-SFNNv16-orange)](https://github.com/official-stockfish/Stockfish)
[![UCI](https://img.shields.io/badge/Protocol-UCI-purple)](https://www.chessprogramming.org/UCI)
[![Stars](https://img.shields.io/github/stars/kryzelmolera7-sys/Berserker-official-chess-engine?style=social)](https://github.com/kryzelmolera7-sys/Berserker-official-chess-engine/stargazers)
</div>

<br>

**Berserker** is a high-performance open-source UCI chess engine featuring a Hybrid MCTS-PVS search core and modern **SFNNv16** neural evaluation.

---

## Overview

Berserker combines deep policy-guided exploration with razor-sharp tactical verification.  
It is designed for strength, clarity, and modern neural network support.

> **Important**  
> Always load a compatible `.nnue` network. The engine will not play at full strength without one.

---

## Features

### Search
- **Hybrid MCTS-PVS** core with continuous Bayesian arbitration
- Multi-threaded Parallel MCTS with Virtual Loss
- Singular Extensions (+2) and Negative Extensions
- Progressive SEE pruning & Late Move Reductions
- Quiescence search with tactical rollouts
- Dynamic aspiration windows and PV-instability time extension
- Syzygy tablebase probing support

### Evaluation
- Full **SFNNv16** architecture (Stockfish 19+ compatible) — *new in v0.9.0*
- Wide accumulator design with king territorial bucketing
- Correction History (CorrHist)
- WDL-aware evaluation scaling

### Interface
- Full UCI protocol support
- MultiPV
- Configurable `SearchMode` (Hybrid / Pure-PVS / Pure-MCTS)
- Works with Cute Chess, Arena, Banksia, Fritz, En Croissant and other UCI GUIs

---

## Getting Started

### Precompiled Binaries

Download the latest release from the [Releases page](https://github.com/kryzelmolera7-sys/Berserker-official-chess-engine/releases).

1. Extract the archive
2. Place a compatible **SFNNv16** `.nnue` file next to the engine (or set the `NNUE_Net` option)
3. Run the engine

### Run with Node / Bun

```bash
# Start the engine
node berserker-cli.js

# Or with Bun
bun berserker-cli.js
