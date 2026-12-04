local root = assert(os.getenv("YLC_REPO_ROOT"))
local timeout_ms = 5000
package.path = root .. "/dev/nvim/ylc.nvim/lua/?.lua;" ..
               root .. "/dev/nvim/ylc.nvim/lua/?/init.lua;" .. package.path
vim.cmd("edit " .. root .. "/build/tools/ylc_nvim_semantic.ylc")
require("ylc").setup()
vim.bo.filetype = "ylc"

-- Check automatic semantic rendering and theme reloads, not just the wire data.
local colors = {
	"let inc = fn value: (Int) -> value + 1;;",
	"inc 2;",
	"let test = module () -> let actual = inc 2;;",
}
vim.api.nvim_buf_set_lines(0, 0, -1, false, colors)
local function has_token(row, col, kind)
	for _, token in ipairs(vim.lsp.semantic_tokens.get_at_pos(0, row, col) or {}) do
		if token.type == kind then
			return true
		end
	end
	return false
end
assert(vim.wait(timeout_ms, function()
	return has_token(0, 4, "function") and has_token(0, 13, "variable")
		and has_token(0, 21, "type") and has_token(1, 0, "function")
		and has_token(2, 4, "function")
end), "missing semantic highlights")
-- Edits replace stale function colors, including recovery from a parse error.
vim.api.nvim_buf_set_lines(0, 0, -1, false, { "let inc =" })
assert(vim.wait(timeout_ms, function() return not has_token(0, 4, "function") end), "stale function color")
vim.api.nvim_buf_set_lines(0, 0, -1, false, { "let inc = 1; inc;" })
assert(vim.wait(timeout_ms, function() return has_token(0, 4, "variable") end), "missing updated color")

vim.cmd("colorscheme default")
for token, group in pairs({ variable = "Normal", ["function"] = "Function", type = "Type" }) do
	local highlight = vim.api.nvim_get_hl(0, { name = "@lsp.type." .. token .. ".ylc" })
	assert(highlight.link == group, vim.inspect(highlight))
end

vim.cmd("syntax on")
vim.cmd("source " .. root .. "/dev/ylc.vim")
vim.api.nvim_buf_set_lines(0, 0, -1, false, { "let voice = @Audio fn value -> value;;" })
for col = 13, 18 do
	local group = vim.fn.synIDattr(vim.fn.synID(1, col, 1), "name")
	assert(group == "ylcMetaIdentifier", group)
	assert(vim.fn.synIDattr(vim.fn.synIDtrans(vim.fn.synID(1, col, 1)), "name") ==
		vim.fn.synIDattr(vim.fn.synIDtrans(vim.fn.hlID("Keyword")), "name"))
end

for _, client in ipairs(vim.lsp.get_clients()) do
	client:stop(true)
end
print("Neovim semantic highlighting passed")
