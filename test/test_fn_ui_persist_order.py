from pathlib import Path


source = Path("fn_ui.ylc").read_text()
transitions = source.index("let drum_transitions =")
selection = source.index("let drum_state_selection =", transitions)
reconcile = source.index("\nsave_blob ();\n", transitions)
assert selection < reconcile
