"""Six-slot editor projection and exact once-only UI routes."""

from copy import deepcopy
import re

from android import Selector, parse_ui
from behavior_state import Incomplete
from jbv1 import PACKAGE, _selector, read_v1_fields
from jbv1_programming_contract import _exact
from jbv1_sweep_write_contract import _table
from jbv1_sweeps import is_push_chooser, read_catalog, read_delete_confirmation, _one

EDITOR_ACTIVITY = PACKAGE + "/.CustomSweepsActivity"
SAVE_TARGET = {
    "package": PACKAGE,
    "resource_id": PACKAGE + ":id/btSave",
    "text": "SAVE",
    "class_name": "android.widget.Button",
    "visible": True,
}
OWNED_NAME = "Unknown.G2"
OWNED_EDITOR_NAME = "Unknown"


def mhz(text):
    if text == "0":
        return 0
    if not isinstance(text, str) or not re.fullmatch(
        r"(?:[1-9][0-9]?)\.[0-9]{3}", text
    ):
        raise Incomplete("sweep field is not a complete observed GHz value")
    whole, fraction = text.split(".")
    value = int(whole) * 1000 + int(fraction)
    if not 0 < value <= 65535:
        raise Incomplete("sweep GHz field is outside the selected numeric domain")
    return value


def ghz(value):
    if type(value) is not int or not 0 <= value <= 65535:
        raise ValueError("sweep MHz needs its exact typed nonnegative edge")
    return "0" if value == 0 else f"{value // 1000}.{value % 1000:03d}"


def read_editor(snapshot):
    if snapshot.foreground_activity != EDITOR_ACTIVITY:
        raise Incomplete("sweep editor is not the actual selected activity")
    nodes = parse_ui(snapshot.raw_xml)
    if any(node.attributes.get("observation-role") for node in nodes):
        raise Incomplete("sweep editor requires original full hierarchy")
    name = _one(nodes, PACKAGE + ":id/etName")
    save = _one(nodes, PACKAGE + ":id/btSave")
    if (
        name.class_name != "android.widget.EditText"
        or not name.text
        or len(name.text) > 128
        or save.class_name != "android.widget.Button"
        or save.text != "SAVE"
    ):
        raise Incomplete("sweep editor lacks its exact original name and Save control")
    ranges, texts, capabilities = [], {}, {}
    for index in range(1, 7):
        pair = []
        for prefix in ("etLower", "etUpper"):
            suffix = prefix + str(index)
            node = _one(nodes, PACKAGE + ":id/" + suffix)
            if node.class_name != "android.widget.EditText":
                raise Incomplete("sweep field is not the actual native EditText")
            texts[suffix] = node.text
            capabilities[suffix] = {
                "enabled": node.enabled,
                "visible": node.visible,
                "password": node.attributes.get("password"),
                "actions": list(node.action_ids),
                "bounds": list(node.bounds),
            }
            pair.append(mhz(node.text))
        ranges.append({"index": index - 1, "lowerMHz": pair[0], "upperMHz": pair[1]})
    if any(
        not (
            row["lowerMHz"] == row["upperMHz"] == 0
            or 0 < row["lowerMHz"] < row["upperMHz"] <= 65535
        )
        for row in ranges
    ):
        raise Incomplete("sweep editor includes partial zero or reversed edges")
    return {
        "name": name.text,
        "ranges": ranges,
        "texts": texts,
        "capabilities": capabilities,
        "save_enabled": save.enabled,
        "save_clickable": save.clickable,
        "save_actions": list(save.action_ids),
    }


def read_current(snapshot):
    if snapshot.foreground_activity != PACKAGE + "/.V1Screen":
        raise Incomplete("Current Sweeps is outside V1Screen")
    nodes = parse_ui(snapshot.raw_xml)
    if _one(nodes, PACKAGE + ":id/tvMessageTitle").text != "Current Sweeps":
        raise Incomplete("Current Sweeps has no complete actual title")
    message = _one(nodes, PACKAGE + ":id/tvMessage").text
    rows = []
    for number, line in enumerate(message.splitlines(), 1):
        match = re.fullmatch(
            r"([1-6]):  (?:(disabled)|([0-9]{1,5}) - ([0-9]{1,5}))", line
        )
        if match is None or int(match[1]) != number:
            raise Incomplete(
                "Current Sweeps rows are missing, duplicated, reordered or partial"
            )
        if not match[2] and (int(match[3]) == 0 or int(match[4]) == 0):
            raise Incomplete(
                "inactive app rows must be captured as the literal disabled label"
            )
        rows.append(
            {
                "index": number - 1,
                "lowerMHz": 0 if match[2] else int(match[3]),
                "upperMHz": 0 if match[2] else int(match[4]),
            }
        )
    try:
        return _table(rows)
    except ValueError as exc:
        raise Incomplete(
            "Current Sweeps is not a complete six-slot K/Ka table"
        ) from exc


def read_fields(snapshot):
    if is_push_chooser(snapshot):
        return {"screen": "sweep_push_chooser"}
    if snapshot.foreground_activity == EDITOR_ACTIVITY:
        body = read_editor(snapshot)
        return {
            "screen": "sweeps_editor",
            "sweep_editor": body,
            "sweep_ranges": deepcopy(body["ranges"]),
            "sweep_name": body["name"],
        }
    if snapshot.foreground_activity == PACKAGE + "/.CustomSweepsListActivity":
        try:
            return {
                "screen": "delete_sweep_confirmation",
                "delete_confirmation": read_delete_confirmation(snapshot),
            }
        except Incomplete:
            return {"screen": "sweeps_catalog", "catalog": read_catalog(snapshot)}
    nodes = parse_ui(snapshot.raw_xml)
    titles = [
        n
        for n in nodes
        if n.package == PACKAGE
        and n.resource_id == PACKAGE + ":id/tvMessageTitle"
        and n.visible
    ]
    if titles and any(n.text == "Current Sweeps" for n in titles):
        buttons = [
            n
            for n in nodes
            if _selector(
                "btOK",
                text="OK",
                class_name="android.widget.Button",
                enabled=True,
                clickable=True,
            ).matches(n)
        ]
        return {
            "screen": "current_sweeps",
            "current_sweeps": read_current(snapshot),
            "current_sweeps_text": _one(nodes, PACKAGE + ":id/tvMessage").text,
            "current_sweeps_dismissible": len(buttons) == 1
            and 16 in buttons[0].action_ids,
        }
    fields = read_v1_fields(snapshot)
    profiles = [n for n in nodes if _selector("tvProfileSweeps").matches(n)]
    if len(profiles) == 1:
        fields["programming_profile_label"] = profiles[0].text
    menu_text = {
        PACKAGE + "/.MainActivity": "Sweeps",
        PACKAGE + "/.V1Screen": "SWEEPS",
    }.get(snapshot.foreground_activity)
    menus = [
        n
        for n in nodes
        if menu_text is not None and _selector("tvSweeps", text=menu_text).matches(n)
    ]
    fields["sweeps_menu_visible"] = len(menus) == 1
    fields["sweeps_menu_text"] = menus[0].text if len(menus) == 1 else None
    fields["quick_cf_visible"] = all(
        len(
            [
                n
                for n in nodes
                if _selector(
                    suffix,
                    text=text,
                    class_name="android.widget.TextView",
                    enabled=True,
                    clickable=True,
                ).matches(n)
            ]
        )
        == 1
        for suffix, text in (("tvCF", "CF"), ("tvClose", "CLOSE"), ("tvX", "X"))
    )
    return fields


def admit_editor(fields, expected, *, name=OWNED_EDITOR_NAME):
    body = (
        fields.get("sweep_editor") if fields.get("screen") == "sweeps_editor" else None
    )
    if (
        not isinstance(body, dict)
        or body.get("name") != name
        or not _exact(body.get("ranges"), _table(expected))
        or body.get("save_enabled") is not True
        or body.get("save_clickable") is not True
        or 16 not in body.get("save_actions", [])
    ):
        raise Incomplete(
            "sweep editor differs from its owned exact table/name or lacks Save admission"
        )
    return body


class EditorNavigation:
    def __init__(self, driver):
        self.driver = driver

    def set_upper(self, body, expected_table):
        wanted = _table(expected_table)
        old = body["ranges"]
        changed = [
            (i, k)
            for i in range(6)
            for k in ("lowerMHz", "upperMHz")
            if old[i][k] != wanted[i][k]
        ]
        if changed != [(1, "upperMHz")] or body.get("name") != OWNED_EDITOR_NAME:
            raise Incomplete("this editor input owns only Ka slot1 upper edge")
        suffix = "etUpper2"
        capability = body["capabilities"][suffix]
        if (
            capability.get("enabled") is not True
            or capability.get("visible") is not True
            or capability.get("password") != "false"
            or 2097152 not in capability.get("actions", [])
        ):
            raise Incomplete(
                "Ka upper field lacks actual visible native SET_TEXT capability"
            )
        selector = Selector(
            package=PACKAGE,
            resource_id=PACKAGE + ":id/" + suffix,
            class_name="android.widget.EditText",
            text=body["texts"][suffix],
            visible=True,
        )
        context = tuple(
            Selector(
                package=PACKAGE,
                resource_id=PACKAGE + ":id/" + key,
                text=body["texts"][key],
                visible=True,
            )
            for key in ("etLower1", "etUpper1", "etLower2")
        )
        return self.driver._semantic_control(
            "set_owned_ka_upper",
            selector,
            ghz(wanted[1]["upperMHz"]),
            "semantic_set_text",
            parameters={"text": ghz(wanted[1]["upperMHz"]), "context": context},
        )

    def save(self, body):
        if (
            body.get("name") != OWNED_EDITOR_NAME
            or body.get("save_enabled") is not True
        ):
            raise Incomplete(
                "sweep Save lacks the owned observed name and complete staged body"
            )
        # The native controller also pins four unchanged positive editor fields.
        context = (
            Selector(
                package=PACKAGE,
                resource_id=PACKAGE + ":id/etName",
                text=body["name"],
                visible=True,
            ),
            *(
                Selector(
                    package=PACKAGE,
                    resource_id=PACKAGE + ":id/" + key,
                    text=body["texts"][key],
                    visible=True,
                )
                for key in ("etLower1", "etUpper1", "etLower2", "etUpper2")
            ),
        )
        return self.driver.semantic_click(
            "save_owned_sweep_table", Selector(**SAVE_TARGET), context=context
        )


def admit_inventory(catalog, entries, original, target, *, after_catalog):
    """Logical bodies differing cannot tie in the app's bytewise matcher.

    Editor padding can conservatively refuse a possible tie; it never proves
    serialized-length equality. Persistent pushedSweeps itself is not restored.
    """
    if not _exact(catalog, after_catalog) or not isinstance(entries, list):
        raise Incomplete("read-only sweep inventory changed its catalog")
    if any(row["name"] == OWNED_NAME for row in catalog):
        raise Incomplete("sweep inventory requires no originally generated row")
    if [e.get("catalog_name") for e in entries] != [r["name"] for r in catalog]:
        raise Incomplete("sweep inventory is partial, duplicated or reordered")
    keys = []
    bodies = {}
    for entry in entries:
        fields = entry.get("witness", {}).get("fields", {})
        body = fields.get("sweep_editor", {})
        expected_name = entry["catalog_name"].removesuffix(".G2")
        if fields.get("screen") != "sweeps_editor" or body.get("name") != expected_name:
            raise Incomplete(
                "sweep inventory editor identity differs from its selected catalog row"
            )
        rows = body.get("ranges")
        if (
            type(rows) is not list
            or len(rows) != 6
            or any(
                type(row) is not dict
                or set(row) != {"index", "lowerMHz", "upperMHz"}
                or row["index"] != i
                or any(type(v) is not int for v in row.values())
                or not (
                    row["lowerMHz"] == row["upperMHz"] == 0
                    or 0 < row["lowerMHz"] < row["upperMHz"] <= 65535
                )
                for i, row in enumerate(rows)
            )
        ):
            raise Incomplete(
                "sweep inventory lacks its actual complete six logical rows"
            )
        key = tuple((r["index"], r["lowerMHz"], r["upperMHz"]) for r in rows)
        if key in keys:
            raise Incomplete(
                "named sweep bodies can tie under persistent pushed priority"
            )
        keys.append(key)
        bodies[entry["catalog_name"]] = {"name": body["name"], "ranges": deepcopy(rows)}
    for table in (_table(original), _table(target)):
        key = tuple((r["index"], r["lowerMHz"], r["upperMHz"]) for r in table)
        if key in keys:
            raise Incomplete("owned original/target sweep can tie with a named row")
    return {
        "catalog": deepcopy(catalog),
        "entries": deepcopy(entries),
        "bodies": bodies,
        "selection_effect": "all named logical bodies and both owned tables distinct; no bytewise matcher tie",
        "pushed_sweep_value_restored": False,
        "full_byte_app_database_restoration": False,
    }


def verify_inventory(original, current):
    if not _exact(original["catalog"], current["catalog"]) or not _exact(
        original["bodies"], current["bodies"]
    ):
        raise Incomplete(
            "sweep preservation changed an original named body or catalog metadata"
        )
    return {
        "result": "PASS",
        "selection_effect": current["selection_effect"],
        "pushed_sweep_value_restored": False,
        "full_byte_app_database_restoration": False,
    }
