local ylc = require("ylc")

local ylc_augroup = vim.api.nvim_create_augroup("ylc.nvim.filetype", { clear = true })

vim.api.nvim_create_autocmd({ "BufRead", "BufNewFile" }, {
	group = ylc_augroup,
	pattern = { "*.ylc", "*.ylcnb" },
	callback = function(args)
		vim.bo[args.buf].filetype = "ylc"
	end,
})

vim.api.nvim_create_user_command("YlcOpen", function()
	ylc.open()
end, {})

vim.api.nvim_create_user_command("YlcOpenDebug", function()
	ylc.open_debug()
end, {})

vim.api.nvim_create_user_command("YlcOpenKitty", function()
	ylc.open_kitty()
end, {})

vim.api.nvim_create_user_command("YlcRestart", function()
	ylc.restart()
end, {})

vim.api.nvim_create_user_command("YlcReload", function()
	ylc.reload_or_open()
end, {})

vim.api.nvim_create_user_command("YlcKill", function()
	local output = vim.fn.system({ "pkill", "-x", "ylc" })
	if vim.v.shell_error ~= 0 then
		vim.notify(output ~= "" and vim.trim(output) or "No ylc process signalled", vim.log.levels.WARN)
	end
end, {})

vim.api.nvim_create_user_command("YlcStop", function()
	ylc.stop()
end, {})

vim.api.nvim_create_user_command("YlcRecordStart", function()
	ylc.record_start()
end, {})

vim.api.nvim_create_user_command("YlcRecordStop", function()
	ylc.record_stop()
end, {})

vim.api.nvim_create_user_command("YlcSaveBlob", function()
	ylc.save_blob()
end, {})

vim.api.nvim_create_user_command("YlcSendParagraph", function()
	ylc.send_current_paragraph()
end, {})

vim.api.nvim_create_user_command("YlcSendLine", function()
	ylc.send_current_line()
end, {})

vim.api.nvim_create_user_command("YlcSendNode", function()
	ylc.send_current_node()
end, {})

vim.api.nvim_create_user_command("YlcSelectNode", function()
	ylc.select_current_node()
end, {})

vim.api.nvim_create_user_command("YlcSendBuffer", function()
	ylc.send_buffer()
end, {})

vim.api.nvim_create_user_command("YlcDefinition", function()
	ylc.definition()
end, {})
