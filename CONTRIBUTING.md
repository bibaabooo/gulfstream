# Contributing

## Hard rules
- **No game data in the repository.** No executables, assets, shader binaries or their disassembly, captures,
  screenshots, frame dumps, saves, or logs that contain data from a title. Tests use synthetic inputs only. Derived
  data (shader caches, dumps, timings) lives in folders outside the tree.
- **No SDK files in the repository.** Console SDK headers, libraries and tools are referenced through environment
  variables (see `README.md`), never copied in.
- **No personal data.** Do not commit paths from your machine, user names, or tool metadata. Use the environment
  variables and the neutral defaults.
- **Exact by default.** A translation or emulation either matches the console's behaviour (proven by tests with
  negative controls) or is refused by name and counted. Any approximation is named, counted per frame and at exit,
  behind a switch (default off), and has its own cache keys so strict runs stay byte-identical.
- **0 driver resets.** A change that can hang the GPU is bounded or refused.

## How to work
Measure, form one hypothesis, make one change, then compare A/B against a control with the same build, scene and
duration. Record the result in the module README or `docs/DEVLOG.md`.

GPU work (tests, game runs) goes through `run\gpurun.exe`, one job at a time; game runs use `--exclusive`.

Every environment switch is documented where it is read and listed in `docs/SWITCHES.md` (`tools/gen_index.py`
regenerates the index).
