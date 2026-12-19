# Contributing to V1Simple

Bug reports, documentation improvements, and code changes are welcome.

- For setup or recovery, start with the [installation guide](docs/INSTALLATION.md).
- [Report a bug or ask a question](https://github.com/v1simple/v1simple/issues). Include the Dashboard firmware version and board revision if known.
- For vulnerabilities, use the [private security report form](https://github.com/v1simple/v1simple/security/advisories/new). See the [security policy](SECURITY.md).
- Follow the [code of conduct](CODE_OF_CONDUCT.md).

Keep credentials, network names, locations, device identifiers, and settings
backups out of public issues, pull requests, and commits. Share only the
diagnostic excerpts needed to explain the problem, with private values removed.

## Propose a change

1. [Fork the repository](https://docs.github.com/en/pull-requests/how-tos/work-with-forks/fork-a-repo), clone your fork, and create a branch for your change.
2. Follow the [development guide](docs/DEVELOPMENT.md) for build instructions,
   Git identity and privacy checks for contributor forks, and local tests.
3. Push your branch to your fork and [open a pull request](https://docs.github.com/en/pull-requests/how-tos/create-pull-requests/creating-a-pull-request-from-a-fork)
   against `v1simple/v1simple:main`. Explain what changed, why, and how you
   checked it. For hardware changes, include the board revision and what you observed.

The project’s [CI workflow](.github/workflows/ci.yml) runs on pushes to `main` and `release-candidate` and on manual dispatch.
