#!/usr/bin/env python3
import json
import os
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
INVALID_PARAMS = -32602
INVALID_REQUEST = -32600
SEMANTIC_TOKEN_WIDTH = 5
UTF16_UNIT_BYTES = 2


def run_requests(messages, notifications=None):
    payload = bytearray()
    for message in messages:
        body = json.dumps({"jsonrpc": "2.0", **message}).encode()
        payload.extend(f"Content-Length: {len(body)}\r\n\r\n".encode() + body)

    process = subprocess.run(
        [os.environ.get("YLC_LSP_SERVER", ROOT / "build/tools/ylc_lsp_server")], input=payload,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30,
        env={**os.environ, "YLC_BASE_DIR": str(ROOT)},
    )
    assert process.returncode == 0, process.stderr.decode()
    output = process.stdout
    responses = {}
    while output:
        header, output = output.split(b"\r\n\r\n", 1)
        size = int(header.split(b":", 1)[1])
        message = json.loads(output[:size])
        output = output[size:]
        if "id" in message:
            responses[message["id"]] = message
        elif notifications is not None:
            notifications.append(message)
    return responses


with tempfile.TemporaryDirectory(prefix="ylc-lsp-") as directory:
    (Path(directory) / "DocMod.ylc").write_text(
        "# Add one.\n# Keep the input unchanged.\nlet inc = extern fn Int -> Int;\n"
        "let Audio = extern fn (T: (Double ... -> Double)) -> T;\n"
        "# Play a sample.\n"
        "let basic = @Audio fn buffer: (Double) dur: (Double) -> buffer * dur;;\n"
        "let choose = extern fn Array of Double -> Double;\n"
    )
    uri = (Path(directory) / "test.ylc").as_uri()
    source = 'import libs/audio_jit/SF;\nSF.load_ref "kick.wav"\n'
    messages = [{"id": 1, "method": "initialize", "params": {}}]
    messages.append({"method": "textDocument/didOpen", "params": {
        "textDocument": {"uri": uri, "languageId": "ylc", "version": 1,
                         "text": source}}})

    def request(request_id, method, line, character, **extra):
        messages.append({"id": request_id, "method": f"textDocument/{method}",
                         "params": {"textDocument": {"uri": uri},
                                    "position": {"line": line,
                                                 "character": character},
                                    **extra}})

    request(2, "hover", 1, 6)
    request(16, "prepareRename", 1, 6)
    local_uri = (Path(directory) / "rename.ylc").as_uri()
    messages.append({"method": "textDocument/didOpen", "params": {
        "textDocument": {"uri": local_uri, "languageId": "ylc", "version": 1,
                         "text": "let id = fn b -> b;;\nid 1\n"}}})
    uri = local_uri
    request(3, "prepareRename", 0, 12)
    request(4, "rename", 0, 12, newName="sample")
    request(5, "rename", 0, 12, newName="let")
    request(6, "prepareRename", 1, 6)
    request(7, "prepareRename", 1, 14)
    request(8, "rename", 0, 12, newName="_")
    request(15, "prepareRename", 0, 4)
    doc_uri = (Path(directory) / "docs.ylc").as_uri()
    docs = ("import DocMod; let play_node = extern fn Double -> Double;\n"
            "let x = fn b ->\n  DocMod.inc b;\n  yield 1.5;\n  yield x b\n;;\n"
            "# Local documentation.\nlet local = fn a -> a + 2;;\nlocal 1;\n"
            "# Detached comment.\n\nlet plain = fn a -> a + 3;;\nplain 1;\n"
            "let voice = fn b ->\n  DocMod.basic b 0.1 |> play_node;\n  yield 1.5;\n"
            "  DocMod.basic b (DocMod.choose [|0.5, 1.|]) |> play_node;\n"
            "  yield voice b\n;;\n")
    messages.append({"method": "textDocument/didOpen", "params": {
        "textDocument": {"uri": doc_uri, "languageId": "ylc", "version": 1,
                         "text": docs}}})
    uri_before = uri
    uri = doc_uri
    request(10, "hover", 2, 10)
    request(11, "hover", 8, 2)
    request(12, "hover", 12, 2)
    request(14, "hover", 14, 11)
    request(17, "hover", 16, 11)
    request(18, "hover", 16, docs.splitlines()[16].index("choose") + 1)
    uri = (Path(directory) / "pipeline.ylc").as_uri()
    messages.append({"method": "textDocument/didOpen", "params": {
        "textDocument": {"uri": uri, "languageId": "ylc", "version": 1,
                         "text": "open DocMod;\nimport std/Arrays;\ninc 1\n|> inc\n|> inc\n"}}})
    request(19, "hover", 2, 1)
    uri = uri_before
    messages.append({"id": 13, "method": "shutdown", "params": None})
    responses = run_requests(messages)

    pipeline = responses[19]["result"]
    assert pipeline and pipeline["contents"]["value"].startswith("`inc : (Int -> Int)`"), pipeline

    hover = responses[2]["result"]
    assert hover and "load_ref : (String ->" in hover["contents"]["value"], hover
    assert hover["range"] == {"start": {"line": 1, "character": 3},
                              "end": {"line": 1, "character": 11}}, hover

    imported_hover = responses[10]["result"]
    assert imported_hover and "inc : (Int -> Int)" in imported_hover["contents"]["value"], imported_hover
    assert imported_hover["contents"]["value"].endswith(
        "\n\nAdd one.\nKeep the input unchanged."), imported_hover
    assert "Local documentation." in responses[11]["result"]["contents"]["value"], responses[11]
    assert "Detached comment." not in responses[12]["result"]["contents"]["value"], responses[12]
    decorated = responses[14]["result"]
    assert decorated and "basic : (Double -> (Double -> Double))" in decorated["contents"]["value"], decorated
    assert "Play a sample." in decorated["contents"]["value"], decorated
    assert responses[17]["result"]["contents"] == decorated["contents"], responses[17]
    assert "choose : (Array of Double -> Double)" in responses[18]["result"]["contents"]["value"], responses[18]

    prepared = responses[3].get("result")
    assert prepared == {"range": {"start": {"line": 0, "character": 12},
                                  "end": {"line": 0, "character": 13}},
                        "placeholder": "b"}, responses[3]
    edits = responses[4]["result"]["changes"][uri]
    assert [edit["range"]["start"]["character"] for edit in edits] == [12, 17], edits
    assert all(edit["newText"] == "sample" for edit in edits), edits
    assert responses[5].get("error", {}).get("code") == INVALID_PARAMS, responses[5]
    assert responses[6].get("result", "missing") is None, responses[6]
    assert responses[7].get("result", "missing") is None, responses[7]
    assert responses[8].get("error", {}).get("code") == INVALID_PARAMS, responses[8]
    assert responses[15].get("result") == {
        "range": {"start": {"line": 0, "character": 4},
                  "end": {"line": 0, "character": 6}},
        "placeholder": "id"}, responses[15]
    assert responses[16].get("result", "missing") is None, responses[16]
    assert responses[1]["result"]["capabilities"]["renameProvider"] == {
        "prepareProvider": True}, responses[1]

    (Path(directory) / "Leaf.ylc").write_text(
        "# Trigger an impulse.\nlet pulse = extern fn Double -> Double;\n")
    (Path(directory) / "Bridge.ylc").write_text("open Leaf;\n")
    (Path(directory) / "Outer.ylc").write_text("open Bridge;\n")
    uri = (Path(directory) / "reexport.ylc").as_uri()
    source = ("open Outer; import Outer;\n"
              "let voice = fn freq ->\n  let t = pulse freq;\n  Outer.pulse t\n;;\n"
              "let pulse = extern fn Int -> Int;\nlet local = pulse 1\n")
    messages = [{"id": 1, "method": "initialize", "params": {}}]
    messages.append({"method": "textDocument/didOpen", "params": {
        "textDocument": {"uri": uri, "languageId": "ylc", "version": 1,
                         "text": source}}})
    request(2, "definition", 2, 12)
    request(3, "hover", 2, 12)
    request(4, "definition", 3, 10)
    request(5, "hover", 3, 10)
    request(6, "definition", 6, 14)
    messages.append({"id": 7, "method": "shutdown", "params": None})
    responses = run_requests(messages)
    leaf_uri = (Path(directory) / "Leaf.ylc").as_uri()
    for request_id in (2, 4):
        assert responses[request_id].get("result") == [{
            "uri": leaf_uri,
            "range": {"start": {"line": 1, "character": 4},
                      "end": {"line": 1, "character": 9}},
        }], responses[request_id]
    for request_id in (3, 5):
        value = responses[request_id]["result"]["contents"]["value"]
        assert "pulse : (Double -> Double)" in value, value
        assert "Trigger an impulse." in value, value
    assert responses[6]["result"][0]["uri"] == uri, responses[6]
    assert responses[6]["result"][0]["range"]["start"]["line"] == 5, responses[6]

    messages = [{"id": 1, "method": "initialize", "params": {}}]

    def complete(request_id, text, line, character):
        nonlocal_uri = (Path(directory) / f"completion{request_id}.ylc").as_uri()
        messages.append({"method": "textDocument/didOpen", "params": {
            "textDocument": {"uri": nonlocal_uri, "languageId": "ylc",
                             "version": 1, "text": text}}})
        messages.append({"id": request_id, "method": "textDocument/completion",
                         "params": {"textDocument": {"uri": nonlocal_uri},
                                    "position": {"line": line,
                                                 "character": character}}})

    complete(2, "import DocMod;\nDocMod.ba\n", 1, 9)
    complete(3, "import DocMod;\nDocMod.\n", 1, 7)
    complete(4, "import Outer;\nOuter.pu\n", 1, 8)
    complete(5, "let outside = 1;\nlet f = fn param ->\n  let local = param;\n  lo\n;;\n", 3, 4)
    complete(6, "let f = fn param ->\n  par\n;;\nlet later = 2\n", 1, 5)
    complete(7, "let f = fn hidden -> hidden;;\nhi\n", 1, 2)
    complete(8, "import DocMod;\nUnknown.ba\n", 1, 10)
    (Path(directory) / "Rack.ylc").write_text("import DocMod;\n")
    complete(10, "import Rack;\nRack.DocMod.ba\n", 1, 14)
    complete(11, "import DocMod;\nlet f = fn DocMod ->\n  DocMod.ba\n;;\n", 2, 11)
    complete(12, "let f = fn param ->\n  \n;;\nlet later = 2\n", 1, 2)
    messages.append({"id": 13, "method": "textDocument/completion", "params": {
        "textDocument": {"uri": (Path(directory) / "completion2.ylc").as_uri()},
        "position": {"line": 1, "character": 9}}})
    messages.append({"id": 9, "method": "shutdown", "params": None})
    responses = run_requests(messages)

    def items(request_id):
        return {item["label"]: item for item in responses[request_id]["result"]["items"]}

    assert set(items(2)) == {"basic"}, responses[2]
    basic = items(2)["basic"]
    assert basic["kind"] == 3 and "Double ->" in basic["detail"], basic
    assert basic["documentation"] == {"kind": "markdown", "value": "Play a sample."}, basic
    assert {"basic", "inc", "choose"} <= set(items(3)), responses[3]
    assert "fn" not in items(3) and "print" not in items(3), responses[3]
    assert set(items(4)) == {"pulse"}, responses[4]
    assert "Trigger an impulse." in items(4)["pulse"]["documentation"]["value"], responses[4]
    assert "local" in items(5), responses[5]
    assert "param" in items(6) and "later" not in items(6), responses[6]
    assert "hidden" not in items(7), responses[7]
    assert not items(8), responses[8]
    assert set(items(10)) == {"basic"}, responses[10]
    assert not items(11), responses[11]
    assert "param" in items(12) and "later" not in items(12), responses[12]
    assert items(12)["param"]["kind"] == 6, responses[12]
    assert set(items(13)) == {"basic"}, responses[13]

    uri = (Path(directory) / "blocks.ylc").as_uri()
    source = ('let before = 0;\n(\n  let text = "ignore ) (";\n'
              '  # Ignore another closing parenthesis: )\n'
              '  (\n    let inner = 1;\n    inner + 2\n  );\n  text\n);\n'
              'let after = 2\n')
    messages = [{"id": 1, "method": "initialize", "params": {}}]
    messages.append({"method": "textDocument/didOpen", "params": {
        "textDocument": {"uri": uri, "languageId": "ylc", "version": 1,
                         "text": source}}})
    messages.append({"id": 2, "method": "textDocument/selectionRange", "params": {
        "textDocument": {"uri": uri}, "positions": [
            {"line": 1, "character": 0}, {"line": 5, "character": 8},
            {"line": 8, "character": 3}, {"line": 9, "character": 0}]}})
    uri = (Path(directory) / "single_block.ylc").as_uri()
    single = "  (1 + (2 * 3));\nlet after = 4\n"
    messages.append({"method": "textDocument/didOpen", "params": {
        "textDocument": {"uri": uri, "languageId": "ylc", "version": 1,
                         "text": single}}})
    messages.append({"id": 3, "method": "textDocument/selectionRange", "params": {
        "textDocument": {"uri": uri}, "positions": [{"line": 0, "character": 9}]}})
    uri = (Path(directory) / "function_block.ylc").as_uri()
    messages.append({"method": "textDocument/didOpen", "params": {
        "textDocument": {"uri": uri, "languageId": "ylc", "version": 1,
                         "text": "let f = fn x ->\n  (\n    x;\n    x + 1\n  )\n;;\nf 1\n"}}})
    messages.append({"id": 5, "method": "textDocument/selectionRange", "params": {
        "textDocument": {"uri": uri}, "positions": [{"line": 3, "character": 5}]}})
    messages.append({"id": 4, "method": "shutdown", "params": None})
    responses = run_requests(messages)
    expected = {"start": {"line": 1, "character": 0},
                "end": {"line": 9, "character": 1}}
    assert all(item["range"] == expected for item in responses[2]["result"]), responses[2]
    assert responses[3]["result"] == [{"range": {
        "start": {"line": 0, "character": 2},
        "end": {"line": 0, "character": single.index(";")}}}], responses[3]
    assert responses[5]["result"] == [{"range": {
        "start": {"line": 0, "character": 0},
        "end": {"line": 6, "character": 0}}}], responses[5]

    uri = (Path(directory) / "record_blocks.ylc").as_uri()
    source = ('let record = extern fn String -> Int;\n#%%\n(\n'
              '# record "take.wav"\nrecord "mix.wav"\n)\n\n(\nrecord "stop"\n)\n')
    messages = [{"id": 1, "method": "initialize", "params": {}},
                {"method": "textDocument/didOpen", "params": {
                    "textDocument": {"uri": uri, "text": source}}},
                {"id": 2, "method": "textDocument/selectionRange", "params": {
                    "textDocument": {"uri": uri}, "positions": [
                        {"line": row, "character": 0} for row in (2, 4, 5)]}},
                {"id": 3, "method": "shutdown", "params": None}]
    responses = run_requests(messages)
    expected = {"range": {"start": {"line": 2, "character": 0},
                          "end": {"line": 5, "character": 1}}}
    assert responses[2]["result"] == [expected] * 3, responses[2]

    messages = [{"id": 1, "method": "initialize", "params": {}},
                {"id": 2, "method": None, "params": {}},
                {"id": 3, "method": "shutdown", "params": None}]
    responses = run_requests(messages)
    assert responses[2].get("error", {}).get("code") == INVALID_REQUEST, responses[2]
    assert responses[3].get("result", "missing") is None, responses[3]

    messages = [{"id": 1, "method": "initialize", "params": {}},
                {"method": "textDocument/didOpen", "params": {
                    "textDocument": {"uri": uri, "text": "let ok = 1\n"}}},
                {"id": 2, "method": "textDocument/selectionRange", "params": {
                    "textDocument": {"uri": uri}, "positions": {}}},
                {"method": "textDocument/didChange", "params": {
                    "textDocument": {"uri": uri}, "contentChanges": {}}},
                {"id": 3, "method": "shutdown", "params": None}]
    responses = run_requests(messages)
    assert responses[2].get("error", {}).get("code") == INVALID_PARAMS, responses[2]
    assert responses[3].get("result", "missing") is None, responses[3]

    messages = [{"id": 1, "method": "initialize", "params": {}},
                {"method": "textDocument/didOpen", "params": {
                    "textDocument": {"uri": uri, "text": "let ok = 1\n"}}}]
    edits = ["let broken = )\n", "", "(", "let f = fn x ->\n  x.\n;;\n",
             "let ok = 1;\nok\n"]
    for version, text in enumerate(edits, 2):
        messages.append({"method": "textDocument/didChange", "params": {
            "textDocument": {"uri": uri, "version": version},
            "contentChanges": [{"text": text}]}})
        messages.append({"id": version, "method": "textDocument/hover", "params": {
            "textDocument": {"uri": uri}, "position": {"line": 1, "character": 0}}})
    messages.append({"id": 7, "method": "shutdown", "params": None})
    responses = run_requests(messages)
    assert set(responses) == set(range(1, 8)), responses
    assert "ok : Int" in responses[6]["result"]["contents"]["value"], responses[6]


# A piped value must not silently become an extra function argument.
with tempfile.TemporaryDirectory(prefix="ylc-lsp-types-") as directory:
    uri = (Path(directory) / "fold.ylc").as_uri()
    source = ("import std/Lists;\nlet lines = [1, 2];\n"
              "let result = lines\n  |> Lists.fold (fn acc x -> acc) [|0|] lines;\n")
    fixed = source.replace("[|0|] lines", "[|0|]")
    messages = [
        {"id": 1, "method": "initialize", "params": {}},
        {"method": "textDocument/didOpen", "params": {"textDocument": {
            "uri": uri, "languageId": "ylc", "version": 1, "text": source}}},
    ]
    for version, text in enumerate((fixed, source, fixed), start=2):
        messages.append({"method": "textDocument/didChange", "params": {
            "textDocument": {"uri": uri, "version": version},
            "contentChanges": [{"text": text}]}})
    messages.append({"id": 2, "method": "shutdown", "params": None})
    notifications = []
    run_requests(messages, notifications)
    diagnostics = [message["params"]["diagnostics"] for message in notifications
                   if message["method"] == "textDocument/publishDiagnostics"]
    assert len(diagnostics) == 4, diagnostics
    for errors in (diagnostics[0], diagnostics[2]):
        assert len(errors) == 1, errors
        error = errors[0]
        assert error["severity"] == 1 and error["source"] == "ylc", error
        assert error["message"].startswith("extra argument: cannot unify"), error
        assert "Array" in error["message"], error
        extra = source.splitlines()[2].index("lines")
        assert error["range"] == {
            "start": {"line": 2, "character": extra},
            "end": {"line": 2, "character": extra + len("lines")}}, error
    assert diagnostics[1] == diagnostics[3] == [], diagnostics

# Abandoned string edits must not poison later document analyses.
for broken in ("print `unfinished", "print `value: {1 + }`;"):
    uri = "file:///tmp/ylc-lsp-string-recovery.ylc"
    fixed = "import std/Lists;\nlet xs = [1, 2];\nlet sum = xs |> Lists.fold (+) 0;\nprint `sum: {sum}`;\n"
    messages = [
        {"id": 1, "method": "initialize", "params": {}},
        {"method": "textDocument/didOpen", "params": {"textDocument": {
            "uri": uri, "languageId": "ylc", "version": 1, "text": broken}}},
        {"method": "textDocument/didChange", "params": {
            "textDocument": {"uri": uri, "version": 2},
            "contentChanges": [{"text": fixed}]}},
        {"id": 2, "method": "shutdown", "params": None},
    ]
    notifications = []
    run_requests(messages, notifications)
    diagnostics = [message["params"]["diagnostics"] for message in notifications
                   if message["method"] == "textDocument/publishDiagnostics"]
    assert diagnostics[0], diagnostics
    assert diagnostics[1] == [], diagnostics

# Semantic colors follow inferred values, including aliases and shadowing.
with tempfile.TemporaryDirectory(prefix="ylc-semantic-") as directory:
    (Path(directory) / "Colors.ylc").write_text("let inc = fn x -> x + 1;;\n")
    uri = (Path(directory) / "colors.ylc").as_uri()
    source = ("import Colors;\n"
              "type Pair = (Int, Int);\n"
              "let add = fn left: (Int) right: (Int) -> left + right;;\n"
              "let alias = add;\n"
              "let answer = alias 1 2;\n"
              "let shadow = fn add: (Int) -> add;;\n"
              "let result = Colors.inc answer;\n"
              'let text = "😀"; add answer 1; # add Int\n'
              "let foreign = extern fn Int -> Int;\n"
              "let apply = fn f: (Int -> Int) value: (Int) -> f value;;\n"
              "answer |> Colors.inc;\n"
              "let values = (first: answer, second: 2);\n"
              "let wrapped = (alias);\n"
              "type Box T = (T, Int);\n"
              "let decorate = fn f -> f;;\n"
              "let decorated = @decorate fn x -> x + 1;;\n"
              "(fn x y -> x + y) 1 2;\n"
              "let choose = fn x -> (fn y -> x + y);;\n"
              "(choose answer) 2;\n"
              "let x = module () -> let value = 1;;\n"
              "let module_alias = x;\n"
              "x.value;\n")
    responses = run_requests([
        {"id": 1, "method": "initialize", "params": {}},
        {"method": "textDocument/didOpen", "params": {"textDocument": {
            "uri": uri, "languageId": "ylc", "version": 1, "text": source}}},
        {"id": 2, "method": "textDocument/semanticTokens/full", "params": {
            "textDocument": {"uri": uri}}},
        {"method": "textDocument/didChange", "params": {
            "textDocument": {"uri": uri, "version": 2},
            "contentChanges": [{"text": "let add = 1; add;"}]}},
        {"id": 3, "method": "textDocument/semanticTokens/full", "params": {
            "textDocument": {"uri": uri}}},
        {"id": 4, "method": "textDocument/semanticTokens/full", "params": {}},
        {"id": 5, "method": "shutdown", "params": None},
    ])
    provider = responses[1]["result"]["capabilities"].get("semanticTokensProvider")
    assert provider and provider["full"], provider
    legend = provider["legend"]["tokenTypes"]

    def decode_tokens(response, source):
        data = response["result"]["data"]
        assert len(data) % SEMANTIC_TOKEN_WIDTH == 0, data
        line = column = 0
        tokens = []
        for offset in range(0, len(data), SEMANTIC_TOKEN_WIDTH):
            delta, start, length, kind, modifiers = data[offset:offset + SEMANTIC_TOKEN_WIDTH]
            assert delta >= 0 and start >= 0 and length > 0, data
            line += delta
            column = start if delta else column + start
            encoded = source.splitlines()[line].encode("utf-16-le")
            word = encoded[column * UTF16_UNIT_BYTES:(column + length) * UTF16_UNIT_BYTES].decode("utf-16-le")
            tokens.append((line, word, legend[kind]))
        return tokens

    tokens = decode_tokens(responses[2], source)
    for expected in [
        (1, "Pair", "type"), (1, "Int", "type"),
        (2, "add", "function"), (2, "left", "variable"),
        (2, "right", "variable"), (2, "Int", "type"),
        (3, "alias", "function"), (3, "add", "function"),
        (4, "answer", "variable"), (4, "alias", "function"),
        (5, "shadow", "function"), (5, "add", "variable"),
        (6, "inc", "function"), (6, "answer", "variable"),
        (7, "add", "function"), (7, "answer", "variable"),
        (8, "foreign", "function"), (8, "Int", "type"),
        (9, "apply", "function"), (9, "f", "function"),
        (9, "value", "variable"), (9, "Int", "type"),
        (10, "answer", "variable"), (10, "inc", "function"),
        (11, "first", "variable"), (11, "second", "variable"),
        (12, "wrapped", "function"), (12, "alias", "function"),
        (13, "Box", "type"), (13, "T", "type"), (13, "Int", "type"),
        (15, "decorated", "function"),
        (15, "x", "variable"), (16, "x", "variable"), (16, "y", "variable"),
        (18, "choose", "function"), (18, "answer", "variable"),
        (19, "x", "function"), (19, "value", "variable"),
        (20, "module_alias", "function"), (20, "x", "function"),
        (21, "x", "function"), (21, "value", "variable"),
    ]:
        assert expected in tokens, (expected, tokens)
    assert (15, "decorate", "function") not in tokens, tokens
    assert tokens.count((5, "add", "variable")) == 2, tokens
    assert tokens.count((7, "add", "function")) == 1, tokens
    assert (7, "Int", "type") not in tokens, tokens
    assert decode_tokens(responses[3], "let add = 1; add;") == [
        (0, "add", "variable"), (0, "add", "variable")]
    assert responses[4]["error"]["code"] == INVALID_PARAMS, responses[4]

# Errors must not remove semantic colors from surrounding valid statements.
for broken in ("let bad = );", "let bad = ;", "let bad = 1 2;",
               'let bad = 1 + "wrong";', "let bad = (", "let bad = fn x ->"):
    uri = "file:///tmp/ylc-lsp-semantic-errors.ylc"
    source = ("let before = fn x -> x + 1;;\n" + broken + "\n"
              "let after = fn x -> x + 2;;\n"
              "let alias = after;\nlet result = alias 1;\nbefore result;\n")
    if not broken.endswith(";"):
        source = source.replace(broken, "") + broken
    messages = [
        {"id": 1, "method": "initialize", "params": {}},
        {"method": "textDocument/didOpen", "params": {"textDocument": {
            "uri": uri, "languageId": "ylc", "version": 1, "text": source}}},
        {"id": 2, "method": "textDocument/semanticTokens/full", "params": {
            "textDocument": {"uri": uri}}},
        {"method": "textDocument/didChange", "params": {
            "textDocument": {"uri": uri, "version": 2},
            "contentChanges": [{"text": "let fresh = fn x -> x;; fresh 1;"}]}},
        {"id": 3, "method": "textDocument/semanticTokens/full", "params": {
            "textDocument": {"uri": uri}}},
        {"id": 4, "method": "shutdown", "params": None},
    ]
    notifications = []
    responses = run_requests(messages, notifications)
    tokens = decode_tokens(responses[2], source)
    for expected in [(0, "before", "function"), (2, "after", "function"),
                     (3, "alias", "function"), (3, "after", "function"),
                     (4, "alias", "function"), (5, "before", "function")]:
        assert expected in tokens, (broken, expected, tokens)
    fixed_tokens = decode_tokens(responses[3], "let fresh = fn x -> x;; fresh 1;")
    assert [word for _, word, _ in fixed_tokens] == ["fresh", "x", "x", "fresh"], fixed_tokens
    assert fixed_tokens[0][2] == fixed_tokens[-1][2] == "function", fixed_tokens
    diagnostics = [message["params"]["diagnostics"] for message in notifications
                   if message["method"] == "textDocument/publishDiagnostics"]
    assert diagnostics[0] and diagnostics[1] == [], (broken, diagnostics)

# Editor analysis must retain test modules and their captured bindings.
for path, source, uses in [
    (ROOT / "std/ArraySort.ylc", (ROOT / "std/ArraySort.ylc").read_text(), [
        ("let actual = sort", "sort", "let sort =", "function"),
        ("let test_input_unchanged = equal_from", "equal_from", "let equal_from =", "function"),
        ("let test_input_unchanged = equal_from values", "values", "let values =", "variable"),
    ]),
    (ROOT / "build/tools/test_module_lsp.ylc",
     "let captured = 3;\n"
     "let test = module () ->\n"
     "  let helper = fn arg -> captured + arg;;\n"
     "  let test_capture = fn () -> helper captured == 6;;\n"
     "  test_capture ();\n;\n", [
         ("let helper = fn arg -> captured", "captured", "let captured =", "variable"),
         ("let test_capture = fn () -> helper", "helper", "let helper =", "function"),
         ("test_capture ()", "test_capture", "let test_capture =", "function"),
     ]),
]:
    uri = path.as_uri()
    lines = source.splitlines()
    messages = [
        {"id": 1, "method": "initialize", "params": {}},
        {"method": "textDocument/didOpen", "params": {"textDocument": {
            "uri": uri, "languageId": "ylc", "version": 1, "text": source}}},
        {"id": 2, "method": "textDocument/semanticTokens/full", "params": {
            "textDocument": {"uri": uri}}},
    ]
    uses = [("let test = module", "test", "let test = module", "function")] + uses
    expected_definitions = []
    for request_id, (use, name, declaration, kind) in enumerate(uses, start=3):
        line = next(i for i, text in enumerate(lines) if use in text)
        column = lines[line].index(name, lines[line].index(use))
        target = next(i for i, text in enumerate(lines) if declaration in text)
        expected_definitions.append((request_id, line, name, kind, target, lines[target].index(name)))
        messages.append({"id": request_id, "method": "textDocument/definition", "params": {
            "textDocument": {"uri": uri}, "position": {"line": line, "character": column}}})
    messages.append({"id": len(uses) + 3, "method": "shutdown", "params": None})
    notifications = []
    responses = run_requests(messages, notifications)
    for message in notifications:
        if message["method"] == "textDocument/publishDiagnostics":
            assert message["params"]["diagnostics"] == [], message
    tokens = decode_tokens(responses[2], source)
    for request_id, line, name, kind, target, column in expected_definitions:
        assert (line, name, kind) in tokens, (path, line, name, tokens)
        assert responses[request_id]["result"] == [{"uri": uri, "range": {
            "start": {"line": target, "character": column},
            "end": {"line": target, "character": column + len(name)}}}], responses[request_id]

# Type annotations and signatures must resolve the identifier under the cursor.
with tempfile.TemporaryDirectory(prefix="ylc-types-") as directory:
    module = Path(directory) / "Shapes.ylc"
    module.write_text("type Point = (x: Double, y: Double);\n")
    uri = (Path(directory) / "types.ylc").as_uri()
    lines = [
        "import Shapes;",
        "open Shapes;",
        "type Path = List of Point;",
        "type Callback = Path -> Shapes.Point;",
        "let apply = fn cb: (Callback) path: (Path) -> cb path;;",
        "let length = extern fn Path -> Int;",
        "type Tree = | Leaf of Point | Branch of List of Tree;",
        "let visit = fn f: (Point -> Path) p: (Shapes.Point) -> f p;;",
    ]
    messages = [
        {"id": 1, "method": "initialize", "params": {}},
        {"method": "textDocument/didOpen", "params": {"textDocument": {
            "uri": uri, "languageId": "ylc", "version": 1,
            "text": "\n".join(lines) + "\n"}}},
    ]
    targets = {"Point": (module.as_uri(), 0), "Path": (uri, 2),
               "Callback": (uri, 3), "Tree": (uri, 6)}
    uses = [(2, "Point"), (3, "Path"), (3, "Point"), (4, "Callback"),
            (4, "Path"), (5, "Path"), (6, "Tree"), (7, "Point"), (7, "Path")]
    for index, (line, name) in enumerate(uses, 2):
        messages.append({"id": index, "method": "textDocument/definition", "params": {
            "textDocument": {"uri": uri},
            "position": {"line": line, "character": lines[line].rindex(name) + 1}}})
    responses = run_requests(messages)
    for index, (line, name) in enumerate(uses, 2):
        target_uri, target = targets[name]
        assert responses[index]["result"] == [{"uri": target_uri, "range": {
            "start": {"line": target, "character": 5},
            "end": {"line": target, "character": 5 + len(name)}}}], (line, name, responses[index])

# Follow the open import from the actual plist and coroutine annotations.
patterns = ROOT / "Patterns.ylc"
dynamics = ROOT / "std/Dynamics.ylc"
source = patterns.read_text()
messages = [
    {"id": 1, "method": "initialize", "params": {}},
    {"method": "textDocument/didOpen", "params": {"textDocument": {
        "uri": patterns.as_uri(), "languageId": "ylc", "version": 1, "text": source}}},
]
for line, text in enumerate(source.splitlines()):
    if "DynamicRef" in text.split('"', 1)[0]:
        messages.append({"id": len(messages), "method": "textDocument/definition",
                         "params": {"textDocument": {"uri": patterns.as_uri()},
                                    "position": {"line": line, "character": text.index("DynamicRef")}}})
responses = run_requests(messages)
target = dynamics.read_text().splitlines().index("type DynamicRef;")
assert len(messages) > 2
for request in messages[2:]:
    result = responses[request["id"]]["result"]
    assert result == [{"uri": dynamics.as_uri(), "range": {
        "start": {"line": target, "character": len("type ")},
        "end": {"line": target, "character": len("type DynamicRef")}}}], (request, result)

# Jump to the constructor itself within the union.
lines = source.splitlines()
target = next(i for i, line in enumerate(lines) if "| PStep of" in line)
column = lines[target].index("PStep")
requests = messages[:2]
for use in ("| PStep steps ->", "PStep (cor_zip"):
    line = next(i for i, text in enumerate(lines) if use in text)
    requests.append({"id": len(requests), "method": "textDocument/definition", "params": {
        "textDocument": {"uri": patterns.as_uri()},
        "position": {"line": line, "character": lines[line].index("PStep")}}})
responses = run_requests(requests)
for request in requests[2:]:
    result = responses[request["id"]]["result"]
    assert result == [{"uri": patterns.as_uri(), "range": {
        "start": {"line": target, "character": column},
        "end": {"line": target, "character": column + len("PStep")}}}], (request, result)

print("LSP feature and crash checks passed")
