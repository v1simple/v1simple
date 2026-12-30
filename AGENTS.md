# V1Simple Engineering

**Keep V1Simple simple, in code and docs.**

Simplicity, functionality and reliability are equally important.

**Process for the sake of process is FORBIDDEN.**

## Engineering

- Respect Valentine’s Law as the foundation. Follow [V1Simple’s product philosophy](docs/VALENTINE_PHILOSOPHY.md), including its documented exceptions.
- Understand the problem before changing anything.
- Choose the simplest reliable solution. Remove unnecessary complexity.
- Give each decision one owner.
- Fix causes before adding workarounds.
- Preserve supported functionality, compatibility and proven protections.
- Leave the code and documentation easier to understand and maintain.

## Verification

- Every test must answer a question. Reuse valid evidence.
- Repeat testing only when relevant conditions change, evidence is invalid or results conflict.
- Test observable behavior. Preserve checks that detect distinct failures.
- Distinguish product failures from test and equipment failures.
- Ground conclusions in source, tests, build output and physical evidence. Identify unknowns.
- Use [behavior traces](docs/behavior/README.md) to locate implementation, tests and verification limits.

## Repository safeguards

- Run `./scripts/check_local_privacy_setup.py` before starting and before handoff or commit. Stop on failure. Never bypass it or substitute CI.
- Keep private information out of public files, logs, commits and artifacts.
- Make the smallest coherent change and inspect the final diff.
- Work on local `main` unless instructed otherwise. Do not push.
- Never bypass hooks, change the tracked hook path or override the verified `origin`.

## Releases

- Run targeted checks while working.
- Build and qualify once locally. Reuse the result when release inputs are unchanged.
- GitHub checks privacy and verifies the [staged package](docs/DEVELOPMENT.md#publish-a-release) before promotion to `main`.
- Verify production builds and packages when changing release workflows.
- Retry delivery with the same verified package.
