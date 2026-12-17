local root = assert(os.getenv("YLC_REPO_ROOT"))
vim.opt.runtimepath:prepend(root .. "/dev/nvim/ylc.nvim")
vim.cmd("filetype plugin on")

-- Comment syntax must also work with the plugin's keymaps disabled.
vim.g.ylc_disable_default_keymaps = true
for _, extension in ipairs({ "ylc", "ylcnb" }) do
	vim.cmd("enew!")
	vim.cmd("file comment_test." .. extension)
	vim.cmd("filetype detect")
	assert(vim.bo.filetype == "ylc", vim.bo.filetype)
	assert(vim.bo.commentstring == "# %s", vim.bo.commentstring)
end

vim.cmd("qa!")
