#!/usr/bin/env python3
"""Validates every preset/example against schemas/soundgraph-v0.1.schema.json.

Usage: test_presets_schema.py <repo_root>
Skips (exit 0 with a notice) when the `jsonschema` package is unavailable.
"""
import json
import pathlib
import sys


def main() -> int:
    root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else ".").resolve()
    try:
        import jsonschema  # noqa: PLC0415
    except ImportError:
        print("SKIP: python package 'jsonschema' not installed")
        return 0

    schema = json.loads((root / "schemas" / "soundgraph-v0.1.schema.json").read_text(encoding="utf-8"))
    jsonschema.Draft202012Validator.check_schema(schema)
    validator = jsonschema.Draft202012Validator(schema)

    files = sorted([*root.glob("presets/*.json"), *root.glob("examples/*.json")])
    if not files:
        print("FAIL: no presets found")
        return 1

    failed = 0
    for path in files:
        doc = json.loads(path.read_text(encoding="utf-8"))
        errors = sorted(validator.iter_errors(doc), key=lambda e: list(e.path))
        if errors:
            failed += 1
            print(f"FAIL {path.relative_to(root)}")
            for err in errors:
                loc = "/".join(str(p) for p in err.path) or "<root>"
                print(f"    {loc}: {err.message}")
        else:
            print(f"OK   {path.relative_to(root)}")

    # Negative check: the schema must reject asset path traversal.
    bad = json.loads(files[0].read_text(encoding="utf-8"))
    bad["assets"] = [{"id": "x", "path": "../escape.wav"}]
    if validator.is_valid(bad):
        print("FAIL schema accepted '../' asset path")
        failed += 1

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
