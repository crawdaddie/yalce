local root = assert(os.getenv("YLC_REPO_ROOT"))
local timeout_ms = 5000
local notices = {}
local fixed = {
	"import std/Lists;",
	"let lines = [1, 2];",
	"let sorted = lines |> Lists.fold (fn acc x -> acc) [|0|];",
	"print `sorted: {sorted}`;",
}
local broken = vim.deepcopy(fixed)
broken[3] = broken[3]:gsub(";%s*$", " lines;")

vim.cmd("edit " .. root .. "/build/tools/ylc_nvim_lsp.ylc")
vim.api.nvim_buf_set_lines(0, 0, -1, false, broken)
local client_id = assert(vim.lsp.start({
	name = "ylc_diagnostics_test",
	cmd = { root .. "/build/tools/ylc_lsp_server" },
	root_dir = root,
	cmd_env = { YLC_BASE_DIR = root },
	handlers = {
		["textDocument/publishDiagnostics"] = function(err, result, ctx, config)
			notices[#notices + 1] = result
			vim.lsp.diagnostic.on_publish_diagnostics(err, result, ctx, config)
		end,
	},
}))
assert(vim.wait(timeout_ms, function() return #vim.diagnostic.get(0) == 1 end), "no type diagnostic")
local error = vim.diagnostic.get(0)[1]
local first = assert(broken[3]:find("lines", 1, true)) - 1
assert(error.lnum == 2 and error.col == first and error.end_col == first + #"lines", vim.inspect(error))

-- An abandoned string must not leave the next edit in the lexer's string state.
vim.api.nvim_buf_set_lines(0, 0, -1, false, { "print `unfinished" })
assert(vim.wait(timeout_ms, function() return #notices >= 2 end), "no string diagnostic")
vim.api.nvim_buf_set_lines(0, 0, -1, false, fixed)
assert(vim.wait(timeout_ms, function() return #notices >= 3 end), "no corrected diagnostic")
assert(#vim.diagnostic.get(0) == 0, vim.inspect(vim.diagnostic.get(0)))

-- Consolidation must clear notifications already queued by a duplicate client.
local duplicate_id = assert(vim.lsp.start({
	name = "ylc_duplicate_test",
	cmd = { root .. "/build/tools/ylc_lsp_server" },
	root_dir = root,
	cmd_env = { YLC_BASE_DIR = root },
}, { reuse_client = function() return false end }))
vim.api.nvim_buf_set_lines(0, 0, -1, false, broken)
assert(vim.wait(timeout_ms, function() return #vim.diagnostic.get(0) == 2 end), "missing duplicate diagnostic")
local duplicate = vim.lsp.get_client_by_id(duplicate_id)
duplicate:notify("textDocument/didChange", {
	textDocument = { uri = vim.uri_from_bufnr(0), version = 10 },
	contentChanges = { { text = table.concat(broken, "\n") } },
})
package.path = root .. "/dev/nvim/ylc.nvim/lua/?.lua;" ..
               root .. "/dev/nvim/ylc.nvim/lua/?/init.lua;" .. package.path
vim.bo.filetype = "ylc"
require("ylc").setup()
assert(vim.wait(timeout_ms, function() return vim.lsp.get_client_by_id(duplicate_id) == nil end), "duplicate did not stop")
vim.api.nvim_buf_set_lines(0, 0, -1, false, fixed)
assert(vim.wait(timeout_ms, function() return #vim.diagnostic.get(0) == 0 end), vim.inspect(vim.diagnostic.get(0)))

-- gd must jump using current Neovim's LSP location API.
vim.api.nvim_buf_set_lines(0, 0, -1, false, { "let target = 41;", "let value = target" })
vim.api.nvim_win_set_cursor(0, { 2, 12 })
require("ylc").definition()
assert(vim.wait(timeout_ms, function()
	local cursor = vim.api.nvim_win_get_cursor(0)
	return cursor[1] == 1 and cursor[2] == 4
end), "go-to-definition did not jump")

vim.lsp.get_client_by_id(client_id):stop(true)
-- Loading plugin commands after setup must preserve automatic attachment.
dofile(root .. "/dev/nvim/ylc.nvim/plugin/ylc.lua")
vim.cmd("hide edit " .. root .. "/build/tools/ylc_attach.ylc")
local function attached()
	return #vim.lsp.get_clients({ bufnr = 0 }) == 1
end
assert(vim.wait(timeout_ms, attached), "no automatic attachment")

local client = vim.lsp.get_clients({ bufnr = 0 })[1]
client:stop(true)
assert(vim.wait(timeout_ms, function() return not attached() end), "client still attached")
vim.cmd("enew | buffer #")
assert(vim.wait(timeout_ms, attached), "no recovery on buffer entry")
vim.lsp.get_clients({ bufnr = 0 })[1]:stop(true)
print("Neovim diagnostic recovery passed")
