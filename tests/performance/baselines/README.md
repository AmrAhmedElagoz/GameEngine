# Instruction-count baselines (F0.8, D17)

`linux-clang-profile.json` is the per-PR baseline: instructions per operation of every
benchmark that is not nightly-only, counted under callgrind by
`scripts/bench.py run --instructions` in CI's linux-clang Profile entry. CI compares
each run with it (`bench.py compare`, 2 % threshold).

- Take it from CI's own artifact (`instructions-linux-clang-Profile`), never from a
  developer machine: the counts depend on the standard library, and CI's container
  uses libstdc++ 12.
- Replace it, unchanged, in the pull request that changes a count on purpose, and on
  every Clang or standard-library upgrade. Say in the pull request which run it came from.
- CI runs agree to about 0.2 % (heap cases); most cases match exactly.
