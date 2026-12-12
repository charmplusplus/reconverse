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

## Feature combinations

Rules and the matrix of feature pairs are in the Charm++ repository,
`doc/internals/feature-combinations.md`
(<https://github.com/charmplusplus/charm/blob/recharm/doc/internals/feature-combinations.md>).
They apply to a pull request that changes `src/`.

- Before review, the description gives a status word for every matrix cell
  the change touches. A change to a cell is made in Charm++'s matrix by a
  pull request there, named in the description.
- A review finding is classified first. In a supported cell: fix it, with a
  test that fails without the fix. Outside: one refusal and an issue.
- A refusal is an abort at the earliest point where both features are known
  (at startup when both are options). Its message names both features, the
  remedy and the cell id, and a `ctest` entry checks the message.
- A set of refusal reasons is one function that every site calls
  (`refusal()` in `src/rescale/rescale.cpp`).
- No timer decides protocol state, and no test orders events by a delay.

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
