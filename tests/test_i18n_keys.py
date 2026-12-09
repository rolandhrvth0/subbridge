import ast
import collections
from pathlib import Path


def test_no_duplicate_translation_keys():
    """A repeated key silently replaces the earlier text (this once put the statistics question's title on the
    translation page)."""
    tree = ast.parse(Path(__file__).resolve().parents[1].joinpath("subbridge/i18n.py").read_text(encoding="utf-8"))
    for node in ast.walk(tree):
        if isinstance(node, ast.Dict) and len(node.keys) > 50:
            c = collections.Counter(k.value for k in node.keys if isinstance(k, ast.Constant))
            assert [k for k, n in c.items() if n > 1] == []
