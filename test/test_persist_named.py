from pathlib import Path
from subprocess import run
from tempfile import TemporaryDirectory


ROOT = Path(__file__).parents[1]
YLC = ROOT / "build/ylc"


with TemporaryDirectory(prefix="ylc-persist-named-") as directory:
    temporary = Path(directory)
    blob = temporary / "state.blob"
    source = temporary / "persist_named.ylc"
    source.write_text(
        '''open libs/persistence/Persistence;
let data = persist_named "gain" [|1.|];
print `{data[0]}\\n`;
'''
    )
    unopened = run(
        [YLC, "--verify-ir", "--base", ROOT, source],
        capture_output=True,
        text=True,
    )
    assert unopened.returncode == 0, unopened.stderr
    assert unopened.stdout.strip() == "1.000000"

    source.write_text(
        f'''open libs/persistence/Persistence;
let path = "{blob}";
let key = "gain";

let _ = ylc_persist_blob_open (cstr path);
let first = persist_named key [|1., 2.|];
first[0] := 9.;
save_blob ();
'''
    )

    written = run(
        [YLC, "--verify-ir", "--base", ROOT, source],
        capture_output=True,
        text=True,
    )
    assert written.returncode == 0, written.stderr

    source.write_text(
        f'''open libs/persistence/Persistence;
let path = "{blob}";
let key = "gain";

let _ = ylc_persist_blob_open (cstr path);
let data = persist_named key [|0., 0.|];
print `{{data[0]}}\\n`;
save_blob ();
'''
    )
    loaded = run(
        [YLC, "--verify-ir", "--base", ROOT, source],
        capture_output=True,
        text=True,
    )

    assert loaded.returncode == 0, loaded.stderr
    assert loaded.stdout.strip() == "9.000000"
