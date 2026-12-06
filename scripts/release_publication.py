#!/usr/bin/env python3
"""Reserve the tested commit's release tag and verify eligibility for delivery."""

from __future__ import annotations

import argparse
import base64
import json
import os
import subprocess
import sys
from collections.abc import Callable
from dataclasses import dataclass
from enum import Enum
from http.client import HTTPException
from pathlib import Path

import prepare_release
from prepare_release import resolve_commit, tag_is_owned_by, write_outputs
import github_release
import release_delivery


ROOT = Path(__file__).resolve().parents[1]


class PublicationError(RuntimeError):
    """Publication cannot proceed without violating a release invariant."""


class Action(str, Enum):
    ATTEMPT_PUBLISH = "attempt_publish"
    PUBLISHED = "published"
    REUSE = "reuse"
    RECOVER = "recover"
    SKIP_MAIN_ADVANCED = "skip_main_advanced"
    FAIL = "fail"


@dataclass(frozen=True)
class PublicationFacts:
    release_sha: str
    base_sha: str
    release_tag: str
    head_sha: str
    dirty: bool
    remote_main_sha: str
    existing_tag_sha: str | None = None
    existing_marker_matches: bool = False
    existing_release_public: bool = False
    push_attempted: bool = False
    push_succeeded: bool | None = None
    updated_main_sha: str | None = None
    updated_tag_sha: str | None = None
    updated_marker_matches: bool = False


@dataclass(frozen=True)
class Decision:
    action: Action
    diagnostic: str
    published: bool = False


@dataclass(frozen=True)
class PublicationResult:
    action: Action
    published: bool
    deploy_pages: bool
    release_sha: str
    tag_object: str | None = None


@dataclass(frozen=True)
class RemoteReleaseRefs:
    main: str
    tag_commit: str | None
    marker_matches: bool
    latest_tag: str
    tag_object: str | None
    main_tags: tuple[str, ...]


def decide_publication(facts: PublicationFacts) -> Decision:
    """Return the publication action for a fully explicit repository snapshot."""

    if facts.head_sha != facts.release_sha:
        return Decision(
            Action.FAIL,
            "Release SHA no longer matches the tested working tree.",
        )
    if facts.dirty:
        return Decision(Action.FAIL, "Refusing to publish a dirty release working tree.")

    if facts.existing_tag_sha is not None:
        if facts.existing_tag_sha != facts.release_sha:
            return Decision(
                Action.FAIL,
                f"Tag {facts.release_tag} already exists at {facts.existing_tag_sha}; "
                "it will not be moved.",
            )
        if not facts.existing_marker_matches:
            return Decision(
                Action.FAIL,
                f"{facts.release_tag} does not carry this run's publication marker.",
            )
        if facts.remote_main_sha != facts.base_sha and not facts.existing_release_public:
            return Decision(
                Action.SKIP_MAIN_ADVANCED,
                f"main advanced before {facts.release_tag} was released; its tag remains reserved.",
            )
        return Decision(
            Action.REUSE,
            f"Tag {facts.release_tag} already points at tested commit "
            f"{facts.release_sha}; reusing it.",
            published=True,
        )

    if facts.remote_main_sha != facts.base_sha:
        return Decision(
            Action.SKIP_MAIN_ADVANCED,
            f"main advanced from {facts.base_sha} to {facts.remote_main_sha}; "
            "the newer merge has its own queued release.",
        )

    if not facts.push_attempted:
        return Decision(Action.ATTEMPT_PUBLISH, "Remote state permits a release tag reservation.")

    if facts.updated_tag_sha == facts.release_sha:
        if not facts.updated_marker_matches:
            return Decision(
                Action.FAIL,
                f"{facts.release_tag} reached the expected commit without this run's "
                "publication marker.",
            )
    if facts.updated_main_sha != facts.base_sha:
        return Decision(
            Action.SKIP_MAIN_ADVANCED,
            f"main advanced from {facts.base_sha} to {facts.updated_main_sha} during tag reservation; "
            "the newer merge has its own queued release.",
        )
    if facts.updated_tag_sha == facts.release_sha:
        return Decision(
            Action.PUBLISHED if facts.push_succeeded else Action.RECOVER,
            f"Verified tag {facts.release_tag} at {facts.release_sha} after the push.",
            published=True,
        )

    return Decision(
        Action.FAIL,
        f"Could not verify the release tag while main remained at {facts.base_sha}.",
    )


def should_deploy_pages(release_tag: str, latest_release_tag: str) -> bool:
    """Only the newest semantic release may replace the Pages installer."""

    return release_tag == latest_release_tag


def run_git(
    root: Path,
    *args: str,
    check: bool = True,
    extra_config: tuple[str, ...] = (),
) -> subprocess.CompletedProcess[str]:
    command = ["git", "-C", str(root)]
    for value in extra_config:
        command.extend(("-c", value))
    command.extend(args)
    result = subprocess.run(
        command,
        check=False,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if check and result.returncode != 0:
        detail = result.stderr.strip() or result.stdout.strip() or "unknown git error"
        raise PublicationError(detail)
    return result


def is_ancestor(root: Path, ancestor: str, descendant: str) -> bool:
    result = run_git(
        root,
        "merge-base",
        "--is-ancestor",
        ancestor,
        descendant,
        check=False,
    )
    if result.returncode not in {0, 1}:
        raise PublicationError(result.stderr.strip() or "git merge-base failed")
    return result.returncode == 0


def read_release_refs(root: Path, remote: str, tag: str, run_id: str, *, refresh=True) -> RemoteReleaseRefs:
    if refresh:
        run_git(root, "fetch", "--force", remote, "main")
        run_git(root, "fetch", "--force", "--tags", remote)
    # Read main and competing tags from one remote advertisement.
    advertisement = run_git(root, "ls-remote", remote, "refs/heads/main", "refs/tags/*")
    refs = dict(line.split("\t")[::-1] for line in advertisement.stdout.splitlines())
    main = refs.get("refs/heads/main")
    if not main:
        raise PublicationError("remote main is unavailable")
    tag_ref = f"refs/tags/{tag}"
    tag_object = refs.get(tag_ref)
    peeled = refs.get(f"{tag_ref}^{{}}")
    local_tag = run_git(root, "rev-parse", "--verify", tag_ref, check=False).stdout.strip()
    matches = bool(peeled and tag_object == local_tag and tag_is_owned_by(root, tag, run_id))
    tags = [ref.removeprefix("refs/tags/v") for ref in refs if ref.startswith("refs/tags/v")]
    versions = [prepare_release.Version.parse(value) for value in tags if prepare_release.SEMVER_RE.fullmatch(value)]
    latest = f"v{max(versions)}" if versions else ""
    main_tags = tuple(f"v{v}" for v in versions
                      if refs.get(f"refs/tags/v{v}^{{}}", refs.get(f"refs/tags/v{v}")) == main)
    return RemoteReleaseRefs(main, peeled or tag_object, matches, latest, tag_object, main_tags)


def public_github_release(tag: str) -> bool:
    if not os.environ.get("GITHUB_REPOSITORY"):
        return False
    api = github_release.Releases()
    data = api.get(f"/tags/{tag}", missing_ok=True)
    return data is not None and not api.check_release(data, tag)["draft"]


def publication_inputs_are_valid(
    release_sha: str,
    base_sha: str,
    release_tag: str,
    release_run_id: str,
) -> None:
    if not release_sha or not base_sha:
        raise PublicationError("release and base SHAs are required")
    if release_sha != base_sha:
        raise PublicationError("release SHA must be the qualified main SHA")
    if not release_tag.startswith("v") or not prepare_release.SEMVER_RE.fullmatch(
        release_tag[1:]
    ):
        raise PublicationError(
            f"invalid release tag {release_tag!r}; expected vMAJOR.MINOR.PATCH"
        )
    if not prepare_release.RUN_ID_RE.fullmatch(release_run_id):
        raise PublicationError(f"invalid GitHub Actions run ID: {release_run_id!r}")


def report_eligibility(
    decision: Decision, refs: RemoteReleaseRefs, tag: str, sha: str, output_path: Path | None,
    already_public: bool | None = None,
) -> PublicationResult:
    if decision.action is Action.FAIL:
        raise PublicationError(decision.diagnostic)
    print(decision.diagnostic if decision.published else f"::notice::{decision.diagnostic}")
    deploy = decision.published and refs.main == sha and should_deploy_pages(tag, refs.latest_tag)
    values = {"published": str(decision.published).lower(), "deploy_pages": str(deploy).lower()}
    if decision.published:
        values["sha"] = sha
    if already_public is not None:
        values["already_public"] = str(already_public).lower()
    write_outputs(output_path, values)
    return PublicationResult(decision.action, decision.published, deploy, sha, refs.tag_object)


def publish_release(
    root: Path,
    *,
    release_sha: str,
    base_sha: str,
    release_tag: str,
    release_run_id: str,
    github_token: str = "",
    remote: str = "origin",
    output_path: Path | None = None,
    has_public_release: Callable[[str], bool] = lambda _tag: False,
    check_only: bool = False,
    resume_object: str = "",
) -> PublicationResult:
    """Reserve an append-only tag and independently confirm publication eligibility."""

    root = root.resolve()
    publication_inputs_are_valid(release_sha, base_sha, release_tag, release_run_id)

    head_sha = run_git(root, "rev-parse", "HEAD").stdout.strip()
    dirty = bool(run_git(root, "status", "--porcelain").stdout.strip())
    if head_sha != release_sha or dirty:
        decision = decide_publication(
            PublicationFacts(
                release_sha=release_sha,
                base_sha=base_sha,
                release_tag=release_tag,
                head_sha=head_sha,
                dirty=dirty,
                remote_main_sha="",
            )
        )
        raise PublicationError(decision.diagnostic)

    refs = read_release_refs(root, remote, release_tag, release_run_id)
    if resume_object and refs.tag_object != resume_object:
        raise PublicationError(f"reservation object changed for {release_tag}")
    if refs.tag_commit is None and refs.main == release_sha:
        version = prepare_release.Version.parse(release_tag[1:])
        if refs.main_tags or (refs.latest_tag and prepare_release.Version.parse(refs.latest_tag[1:]) >= version):
            print(f"::notice::{release_tag} superseded before tag reservation")
            return PublicationResult(Action.SKIP_MAIN_ADVANCED, False, False, release_sha)
    already_public = (
        refs.tag_commit == release_sha and refs.marker_matches
        and (check_only or refs.main != release_sha) and has_public_release(release_tag)
    )
    # Refresh the reservation after the public Release lookup.
    if check_only:
        checked = read_release_refs(root, remote, release_tag, release_run_id)
        if checked.tag_object != refs.tag_object:
            raise PublicationError(f"reservation object changed for {release_tag}")
        refs = checked
    pre_push = decide_publication(
        PublicationFacts(
            release_sha=release_sha,
            base_sha=base_sha,
            release_tag=release_tag,
            head_sha=head_sha,
            dirty=False,
            remote_main_sha=refs.main,
            existing_tag_sha=refs.tag_commit,
            existing_marker_matches=refs.marker_matches,
            existing_release_public=already_public and is_ancestor(root, release_sha, refs.main),
        )
    )
    if pre_push.action is not Action.ATTEMPT_PUBLISH:
        return report_eligibility(
            pre_push, refs, release_tag, release_sha, output_path, already_public if check_only else None,
        )
    if check_only:
        raise PublicationError(f"Could not verify reservation for {release_tag}.")

    local_target = resolve_commit(root, f"refs/tags/{release_tag}")
    if local_target is None:
        run_git(
            root,
            "tag",
            "-a",
            release_tag,
            release_sha,
            "-m",
            f"Release {release_tag}",
            "-m",
            f"Release-Run-ID: {release_run_id}",
        )

    elif local_target != release_sha or not tag_is_owned_by(root, release_tag, release_run_id):
        raise PublicationError(f"Conflicting local reservation for {release_tag}.")

    push_config: tuple[str, ...] = ()
    if github_token:
        auth = base64.b64encode(f"x-access-token:{github_token}".encode("utf-8")).decode("ascii")
        push_config = (f"http.https://github.com/.extraheader=AUTHORIZATION: basic {auth}",)
    tag_ref = f"refs/tags/{release_tag}"
    push = run_git(root, "push", remote, f"{tag_ref}:{tag_ref}", check=False, extra_config=push_config)

    # Git omits unchanged main from a push, so verify both remote refs afterward.
    updated = read_release_refs(root, remote, release_tag, release_run_id)
    terminal = decide_publication(
        PublicationFacts(
            release_sha=release_sha,
            base_sha=base_sha,
            release_tag=release_tag,
            head_sha=head_sha,
            dirty=False,
            remote_main_sha=refs.main,
            push_attempted=True,
            push_succeeded=push.returncode == 0,
            updated_main_sha=updated.main,
            updated_tag_sha=updated.tag_commit,
            updated_marker_matches=updated.marker_matches,
        )
    )
    return report_eligibility(terminal, updated, release_tag, release_sha, output_path)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--release-sha", default=os.environ.get("RELEASE_SHA", ""))
    parser.add_argument("--base-sha", default=os.environ.get("BASE_SHA", ""))
    parser.add_argument("--release-tag", default=os.environ.get("RELEASE_TAG", ""))
    parser.add_argument(
        "--release-run-id", default=os.environ.get("RELEASE_RUN_ID", "")
    )
    parser.add_argument("--remote", default="origin")
    operation = parser.add_mutually_exclusive_group()
    operation.add_argument("--check-eligibility", action="store_true")
    operation.add_argument("--qualified-candidate", action="store_true",
                           help="Promote the package qualified by candidate CI")
    operation.add_argument("--delivery", choices=("complete", "pages", "confirm", "verify"))
    parser.add_argument("--directory", type=Path, default=ROOT / "release")
    parser.add_argument(
        "--github-output",
        type=Path,
        default=Path(os.environ["GITHUB_OUTPUT"])
        if os.environ.get("GITHUB_OUTPUT")
        else None,
    )
    return parser.parse_args()


class Superseded(Exception):
    pass


def promote_candidate(args):
    publication_inputs_are_valid(args.release_sha, args.base_sha, args.release_tag, args.release_run_id)
    receipt = json.loads((args.directory / "qualification.json").read_text(encoding="utf-8"))
    if receipt["source_sha"] != args.release_sha or receipt["tag"] != args.release_tag:
        raise PublicationError("candidate package differs from the selected commit or release version")
    expected = release_delivery.expected_inventory(json.dumps(receipt["assets"]))
    if release_delivery.package.package_inventory(args.directory) != expected:
        raise PublicationError("candidate package bytes differ from the qualified attachments")

    refspec = "+refs/heads/*:refs/remotes/origin/*"
    run_git(args.root, "fetch", "--prune", "--tags", args.remote, refspec)
    selection = prepare_release.select_for_run(args.root, args.release_sha, args.release_run_id, candidate=True)
    if selection["selected"] != "true":
        raise Superseded("the qualified candidate is no longer current")
    if selection["tag"] != args.release_tag or selection["resume_object"] != os.environ.get("RESUME_OBJECT", ""):
        raise PublicationError("release selection changed since qualification")
    if run_git(args.root, "status", "--porcelain").stdout.strip():
        raise PublicationError("promotion requires a clean checkout")

    main_ref = "refs/heads/main"
    refs = run_git(args.root, "ls-remote", args.remote, main_ref, "refs/heads/release-candidate").stdout
    heads = dict(line.split("\t")[::-1] for line in refs.splitlines())
    main = resolve_commit(args.root, "refs/remotes/origin/main")
    if heads.get(main_ref) != main:
        raise Superseded("main changed before promotion")
    if main != args.release_sha:
        if heads.get("refs/heads/release-candidate") != args.release_sha:
            raise Superseded("release-candidate changed before promotion")
        token = os.environ["GITHUB_TOKEN"]
        auth = base64.b64encode(f"x-access-token:{token}".encode()).decode()
        run_git(args.root, "push", args.remote, f"{args.release_sha}:{main_ref}", check=False,
                extra_config=(f"http.https://github.com/.extraheader=AUTHORIZATION: basic {auth}",))
        promoted = run_git(args.root, "ls-remote", args.remote, main_ref).stdout.split()
        if promoted != [args.release_sha, main_ref]:
            raise PublicationError("could not confirm promotion of the qualified commit to main")
    return expected


def deliver(args):
    publication_inputs_are_valid(args.release_sha, args.base_sha, args.release_tag, args.release_run_id)
    if resolve_commit(args.root, "HEAD") != args.release_sha or run_git(args.root, "status", "--porcelain").stdout.strip():
        raise PublicationError("delivery requires the clean triggering CI commit")
    api = github_release.Releases()
    refs = read_release_refs(args.root, args.remote, args.release_tag, args.release_run_id)
    identity = dict(repository=api.repository, sha=args.release_sha, run=args.release_run_id,
                    tag=args.release_tag, tag_object=refs.tag_object)

    def require_current():
        current = read_release_refs(args.root, args.remote, args.release_tag, args.release_run_id, refresh=False)
        if current.tag_commit != args.release_sha or not current.marker_matches or current.tag_object != refs.tag_object:
            raise PublicationError(f"run-owned reservation changed for {args.release_tag}")
        if current.main != args.release_sha or current.latest_tag != args.release_tag:
            raise Superseded(f"{args.release_tag} was superseded")

    require_current()
    if args.delivery == "complete":
        if os.environ["RESERVED_OBJECT"] != refs.tag_object:
            raise PublicationError("annotated tag changed since reservation")
        expected = release_delivery.expected_inventory(os.environ["EXPECTED_ASSETS"])
        release_id, snapshot = release_delivery.complete_release(
            api, args.release_tag, args.release_sha, expected, args.directory, require_current)
        receipt = dict(identity, assets=expected, release_id=release_id, snapshot=snapshot)
        write_outputs(args.github_output, {"receipt": json.dumps(receipt), "deploy_pages": "true"})
    else:
        receipt = json.loads(os.environ["PUBLICATION_RECEIPT"])
        if any(receipt.get(key) != value for key, value in identity.items()):
            raise PublicationError("public package receipt differs from this checkout, run or reservation")
        release_delivery.expected_inventory(json.dumps(receipt["assets"]))
        if args.delivery == "pages":
            release_delivery.recover_pages(api, receipt, args.directory, require_current)
        elif args.delivery == "verify":
            site = os.environ["INSTALLER_URL"]
            release_delivery.verify_live_installer(api, receipt, site, require_current)
            summary = os.environ.get("GITHUB_STEP_SUMMARY")
            if summary:
                with Path(summary).open("a", encoding="utf-8") as output:
                    output.write(f"### Verified {args.release_tag}\n\n"
                                 f"Commit `{args.release_sha}` · [Release](https://github.com/{api.repository}/"
                                 f"releases/tag/{args.release_tag}) · [Installer]({site})\n")
        else:
            release_delivery.confirm_pages(api, receipt, require_current)
        write_outputs(args.github_output, {"eligible": "true"})


def main() -> int:
    args = parse_args()
    try:
        if args.delivery:
            deliver(args)
            return 0
        expected = promote_candidate(args) if args.qualified_candidate else None
        result = publish_release(
            args.root,
            release_sha=args.release_sha,
            base_sha=args.base_sha,
            release_tag=args.release_tag,
            release_run_id=args.release_run_id,
            github_token=os.environ.get("GITHUB_TOKEN", ""),
            remote=args.remote,
            output_path=args.github_output,
            has_public_release=public_github_release,
            check_only=args.check_eligibility,
            resume_object=os.environ.get("RESUME_OBJECT", ""),
        )
        if result.deploy_pages and not args.check_eligibility:
            write_outputs(args.github_output, {"tag_object": result.tag_object})
            if expected is not None:
                write_outputs(args.github_output, {"expected": json.dumps(expected)})
    except Superseded as exc:
        print(f"::notice::{exc}")
    except (OSError, ValueError, KeyError, TypeError, HTTPException, RuntimeError) as exc:
        print(f"::error::{exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
