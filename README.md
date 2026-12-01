# Biwa

Biwa is a Nintendo Switch static recompilation framework targeting Windows x64. It translates AArch64 machine code to C ahead of time, then links that code with a shared runtime and a version-specific game port. Ports own their configuration and hooks. The core owns reusable CPU, operating-system, and graphics behavior.

The [architecture](docs/architecture.md) describes the pipeline, the port contract, how Biwa builds on the original project, and the bring-up milestones. This repository starts with a design and a synthetic native execution milestone.

Biwa uses local game inputs. Repository fixtures are synthetic or redistributable homebrew.

[GPL-3.0](LICENSE)
