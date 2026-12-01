local root = assert(os.getenv("YLC_REPO_ROOT"))

package.path = root .. "/dev/nvim/ylc.nvim/lua/?.lua;" ..
               root .. "/dev/nvim/ylc.nvim/lua/?/init.lua;" .. package.path

local sent = {}
local cmd_seen = nil

vim.notify = function() end
vim.fn.termopen = function(cmd)
	cmd_seen = cmd
	return 42
end
vim.fn.jobwait = function()
	return { -1 }
end
vim.fn.chansend = function(_, text)
	sent[#sent + 1] = text
	return 1
end

vim.cmd("edit /tmp/ylc_nvim_marker.ylc")
vim.api.nvim_buf_set_lines(0, 0, -1, false, {
	"let boot = 1;",
	"",
	"#%%",
	"let stop = 2;",
})

local ylc = require("ylc")
ylc.setup({
	cmd = { "ylc-test" },
	lsp = { enabled = false },
})
ylc.send("let check = boot;")

vim.wait(1000, function()
	return #sent > 0
end, 10)

assert(vim.deep_equal(cmd_seen, { "ylc-test", "-i" }), vim.inspect(cmd_seen))
assert(sent[1] == "let boot = 1;\n\n", vim.inspect(sent))
assert(sent[2] == "let check = boot;\n\n", vim.inspect(sent))
assert(not sent[1]:find("#%%", 1, false), vim.inspect(sent))
assert(not sent[1]:find("let stop", 1, false), vim.inspect(sent))

vim.api.nvim_win_set_cursor(0, { 4, 0 })
ylc.send_selection_or_current_chunk()

assert(sent[3] == "let stop = 2;\n\n", vim.inspect(sent))

vim.cmd("normal! " .. string.char(27))
vim.cmd("edit! /tmp/ylc_nvim_prelude.ylc")
local lines = {
	"let modulator = extern fn () -> Int;",
	"let voice = extern fn Int -> Int;",
	"let play_node = extern fn Int -> Int;",
	"#%%",
	"(",
	"let modulation = modulator ();",
	"voice modulation |> play_node",
	");",
	"",
	"(",
	"voice (modulator ()) |> play_node",
	")",
}
vim.api.nvim_buf_set_lines(0, 0, -1, false, lines)
sent = {}
ylc.open()
vim.wait(1000, function()
	return #sent > 0
end, 10)

assert(vim.deep_equal(cmd_seen, { "ylc-test", "-i" }), vim.inspect(cmd_seen))
assert(#sent == 1 and sent[1]:find("let play_node", 1, true), vim.inspect(sent))
assert(not sent[1]:find("#%%", 1, true), vim.inspect(sent))
assert(not sent[1]:find("let modulation", 1, true), vim.inspect(sent))

local ready = false
local client_id = vim.lsp.start({
	name = "ylc_block_test",
	cmd = { root .. "/build/tools/ylc_lsp_server" },
	root_dir = root,
	cmd_env = { YLC_BASE_DIR = root },
	on_init = function()
		ready = true
	end,
})
assert(client_id and vim.wait(5000, function() return ready end, 10), "LSP did not start")

for _, row in ipairs({ 5, 6, 7, 8 }) do
	vim.cmd("normal! " .. string.char(27))
	vim.api.nvim_win_set_cursor(0, { row, 0 })
	ylc.send_selection_or_current_chunk()
	local text = sent[#sent]
	assert(text == "( \\\nlet modulation = modulator (); \\\nvoice modulation |> play_node \\\n)\n\n", vim.inspect(text))
	assert(vim.fn.getpos("'<")[2] == 5 and vim.fn.getpos("'>")[2] == 8,
		vim.inspect({ vim.fn.getpos("'<"), vim.fn.getpos("'>") }))
end

vim.cmd("normal! " .. string.char(27))
vim.api.nvim_win_set_cursor(0, { 11, 0 })
ylc.send_selection_or_current_chunk()
assert(sent[#sent] == "( \\\nvoice (modulator ()) |> play_node \\\n)\n\n", vim.inspect(sent[#sent]))

vim.cmd("normal! " .. string.char(27))
vim.api.nvim_buf_set_lines(0, 0, -1, false, {
	"let record = extern fn String -> Int;",
	"#%%",
	"(",
	'# record "take.wav"',
	'record "mix.wav"',
	")",
	"",
	"(",
	'record "stop"',
	")",
})

for _, row in ipairs({ 3, 5, 6 }) do
	vim.cmd("normal! " .. string.char(27))
	vim.api.nvim_win_set_cursor(0, { row, 0 })
	ylc.send_selection_or_current_chunk()
	assert(sent[#sent] == '( \\\n# record "take.wav" \\\nrecord "mix.wav" \\\n)\n\n',
		vim.inspect(sent[#sent]))
end

vim.lsp.get_client_by_id(client_id):stop(true)

-- Block selection must survive an unavailable LSP.
vim.lsp.get_clients = function() return {} end
for _, row in ipairs({ 3, 4, 5, 6 }) do
	vim.cmd("normal! " .. string.char(27))
	vim.api.nvim_win_set_cursor(0, { row, 0 })
	ylc.send_selection_or_current_chunk()
	assert(sent[#sent] == '( \\\n# record "take.wav" \\\nrecord "mix.wav" \\\n)\n\n',
		vim.inspect(sent[#sent]))
end

vim.cmd("normal! " .. string.char(27))
local nested = {
	"(",
	'  let text = "ignore ) (";',
	"  # Ignore )",
	"  (record text)",
	")",
}
local buffer = { "#%%" }
vim.list_extend(buffer, nested)
vim.list_extend(buffer, { "(", 'record "stop"', ")" })
vim.api.nvim_buf_set_lines(0, 0, -1, false, buffer)
vim.api.nvim_win_set_cursor(0, { 5, 4 })
ylc.send_selection_or_current_chunk()
assert(sent[#sent] == table.concat(nested, " \\\n") .. "\n\n", vim.inspect(sent[#sent]))

vim.cmd("normal! " .. string.char(27))
vim.api.nvim_buf_set_lines(0, 0, -1, false, {
	"#%%",
	"import libs/audio_jit/Record;",
	"(",
	"  Record.stop ()",
	")",
})

-- Active visual bounds must replace the previous block's saved marks.
for _, keys in ipairs({ "V", "v$" }) do
	vim.cmd("normal! " .. string.char(27))
	vim.fn.setpos("'<", { 0, 3, 1, 0 })
	vim.fn.setpos("'>", { 0, 4, 16, 0 })
	vim.api.nvim_win_set_cursor(0, { 2, 0 })
	vim.cmd("normal! " .. keys)
	ylc.send_selection_or_current_chunk()
	assert(sent[#sent] == "import libs/audio_jit/Record;\n\n", vim.inspect(sent[#sent]))
end

vim.cmd("normal! " .. string.char(27))
vim.api.nvim_buf_set_lines(0, 1, 2, false, { "xximportyy" })
for _, keys in ipairs({ "0llv5l", "07lv5h" }) do
	vim.cmd("normal! " .. string.char(27))
	vim.api.nvim_win_set_cursor(0, { 2, 0 })
	vim.cmd("normal! " .. keys)
	ylc.send_selection_or_current_chunk()
	assert(sent[#sent] == "import\n\n", vim.inspect(sent[#sent]))
end

-- Recording commands use the REPL without changing the source buffer.
vim.cmd("normal! " .. string.char(27))
dofile(root .. "/dev/nvim/ylc.nvim/plugin/ylc.lua")
local before = vim.api.nvim_buf_get_lines(0, 0, -1, false)
local count = #sent
vim.cmd("YlcRecordStart")
assert(sent[count + 1] == "import libs/audio_jit/Record; Record.main ();\n\n", vim.inspect(sent))
vim.cmd("YlcRecordStop")
assert(sent[count + 2] == "import libs/audio_jit/Record; Record.stop ();\n\n", vim.inspect(sent))
assert(#sent == count + 2, vim.inspect(sent))
assert(vim.deep_equal(before, vim.api.nvim_buf_get_lines(0, 0, -1, false)))
