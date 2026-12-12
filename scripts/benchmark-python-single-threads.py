#!/usr/bin/env python3
"""Measure independent single-environment Gym steps across Python threads."""

from __future__ import annotations

import argparse
import statistics
import time
from concurrent.futures import ThreadPoolExecutor

from vcmi_battle_gym import BattleGymEnv


def measure(workers: int, steps: int, seed: int) -> float:
    environments = [
        BattleGymEnv(
            seed=seed,
            action_encoding="index",
            include_legal_actions_in_info=False,
        )
        for lane in range(workers)
    ]
    try:
        for environment in environments:
            environment.reset(seed=seed)
            for _ in range(32):
                _, _, terminated, truncated, _ = environment.step(0)
                if terminated or truncated:
                    environment.reset()

        def run_lane(environment: BattleGymEnv) -> int:
            completed = 0
            while completed < steps:
                _, _, terminated, truncated, _ = environment.step(0)
                completed += 1
                if terminated or truncated:
                    environment.reset()
            return completed

        start = time.perf_counter()
        with ThreadPoolExecutor(max_workers=workers) as executor:
            decisions = sum(executor.map(run_lane, environments))
        return decisions / (time.perf_counter() - start)
    finally:
        for environment in environments:
            environment.close()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--workers", type=int, default=4, help="independent environments and Python threads")
    parser.add_argument("--steps", type=int, default=500, help="decisions per environment and run")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--seed", type=int, default=0x175)
    args = parser.parse_args()
    if min(args.workers, args.steps, args.repeats) <= 0:
        parser.error("workers, steps, and repeats must be positive")
    rates = [measure(args.workers, args.steps, args.seed) for _ in range(args.repeats)]
    print(
        f"workers={args.workers} envs={args.workers} steps_per_env={args.steps} "
        f"repeats={args.repeats} decisions_per_second_median={statistics.median(rates):.1f} "
        f"range={min(rates):.1f}-{max(rates):.1f}"
    )


if __name__ == "__main__":
    main()
