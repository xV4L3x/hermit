import pytest

import cli.repl as repl_mod


@pytest.fixture
def shown(monkeypatch):
    """Records what the REPL would show: (title, rows) per show_list call."""
    calls = []
    monkeypatch.setattr(repl_mod, "show_list",
                        lambda rows, title="", **kw: calls.append((title, rows)))
    return calls
