"""Explicit controlled-model copies shared by ordinary JBV1 behavior suites."""
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import re

from behavior_state import Incomplete, atomic_json
from jbv1_profiles import load_detector_model
from jbv1_programming_contract import _exact


def load_standard_model(value, *, expected_sha256=None):
    admitted = load_detector_model(value, expected_sha256=expected_sha256)
    model = admitted["model"]
    if (len(model["sweepDefinitions"]) != 2
            or [model[key] for key in ("mainVolume", "mutedVolume", "savedMainVolume", "savedMutedVolume")] != [4, 0, 4, 0]):
        raise ValueError("selected JBV1 case requires the controlled two-slot L/7F/current and saved four-zero model")
    return admitted


def copy_model(runner, suite, *, loader=load_standard_model):
    """Admit again before setup and copy actual bytes, never a private default."""
    if not isinstance(suite, str) or not re.fullmatch(r"jbv1-[a-z-]+", suite):
        raise ValueError("unsupported fixture-copy scope")
    try:
        admitted = loader(runner.args.detector_model,
            expected_sha256=getattr(runner.args, "detector_model_sha256", None))
        raw = Path(admitted["source"]["path"]).read_bytes()
    except (ValueError, OSError) as exc:
        raise Incomplete(str(exc)) from exc
    if hashlib.sha256(raw).hexdigest() != admitted["source"]["sha256"]:
        raise Incomplete("selected model changed before its immutable copy")
    output = Path(runner.directory)
    copied = output / (suite + "-input.json")
    canonical = output / (suite + "-model.json")
    for path, body in ((copied, raw), (canonical, (json.dumps(admitted["model"], sort_keys=True, allow_nan=False)+"\n").encode())):
        with path.open("xb") as stream:
            stream.write(body)
        path.chmod(0o600)
    source = deepcopy(admitted["source"])
    source.update(copied_input_path=copied.name, copied_input_sha256=hashlib.sha256(raw).hexdigest(),
        selected_model_path=canonical.name, selected_model_sha256=hashlib.sha256(canonical.read_bytes()).hexdigest())
    runner.plan.setdefault("jbv1_fixtures", {})[suite] = source
    atomic_json(output / "observations.json", runner.plan)
    return {"model": deepcopy(admitted["model"]), "source": source}


def admit_model_copy(directory, suite, model, *, loader=load_standard_model):
    directory = Path(directory)
    plan = json.loads((directory / "observations.json").read_bytes())
    source = plan.get("jbv1_fixtures", {}).get(suite, {})
    for name_key, digest_key in (("copied_input_path", "copied_input_sha256"), ("selected_model_path", "selected_model_sha256")):
        name = source.get(name_key)
        if not isinstance(name, str) or Path(name).name != name:
            raise Incomplete("fixture copy path is not the owned run-local filename")
        path = directory / name
        if path.is_symlink() or not path.is_file() or hashlib.sha256(path.read_bytes()).hexdigest() != source.get(digest_key):
            raise Incomplete("fixture copy changed after admission")
    if source.get("sha256") != source["copied_input_sha256"]:
        raise Incomplete("copied fixture is not its original explicit input")
    try:
        admitted = loader(directory/source["copied_input_path"], expected_sha256=source["sha256"])
    except (ValueError, OSError) as exc:
        raise Incomplete(str(exc)) from exc
    canonical = json.loads((directory/source["selected_model_path"]).read_bytes())
    if not _exact(admitted["model"], canonical) or not _exact(canonical, model):
        raise Incomplete("fixture copies do not rejoin the owned original model")
    return canonical
