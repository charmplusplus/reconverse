# Working on Reconverse with an AI coding agent

This file is read by agent tools that look for `AGENTS.md`; `CLAUDE.md`
next to it imports it for Claude Code. It says where the knowledge is, not
how to code. Charm++ has a matching file at the top of its repository.

## Read these first

- **`README.md`**: building, running, the runtime options, and the
  user-facing behaviour of each feature.
- **`doc/internals/`**: how the runtime works inside, one chapter per
  subsystem, with the files in `src/` each chapter describes. Start at
  `doc/internals/README.md`. A change to a subsystem that has a chapter
  updates the chapter in the same pull request.
- **`doc/converse-and-reconverse.md`**: how Reconverse differs from classic
  Converse.
- **The practitioner notes**, <https://github.com/charmplusplus/charm-notes>:
  dated lessons from real runs, machine profiles, and an LCI reference.
  Prefer a dated note over general memory of Converse when they disagree,
  and say which note you relied on.

## Testing

- `ctest` in the build directory runs the tests under `tests/`; the CI
  configurations are in `.github/workflows/ci.yml`. A change to the
  runtime is expected to come with a test that reaches it.
- `.github/workflows/charm-ci.yml` builds Charm++ (branch `recharm`)
  against the pull request's tree and runs its test tier, as an advisory
  check.

## Conventions

- Comments describe the code as it is: what it does, or what a field
  holds. The reasons go in `doc/internals/`, and the history in the pull
  request description and the commit messages.
- Prefer short comments, a line or two at the place in the code. A
  precondition, the meaning of a return value, or an order a caller must
  keep is stated as a fact. An explanation of a mechanism, a flow or a
  protocol goes in the subsystem's chapter in `doc/internals/`, updated in
  the same pull request, and the comment can point to the section. A
  longer comment is fine where the code would be hard to follow without
  it, for example a test that describes the scenario it sets up.
- The default branch is `main`. Charm++ consumes Reconverse as its
  `contrib/reconverse` submodule, pinned to a commit of `main`.
