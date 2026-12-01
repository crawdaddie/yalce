local root = vim.env.YLC_REPO_ROOT or vim.fn.getcwd()
vim.opt.rtp:append(root .. '/dev/nvim/tracker_csv.nvim')
vim.cmd('runtime ftdetect/tracker_csv.lua')
vim.cmd('runtime plugin/tracker_csv.lua')
for _, filename in ipairs({ 'drums.csv', 'drums.ylc-csv' }) do
  assert(vim.filetype.match({ filename = filename }) == 'tracker_csv', filename .. ' not detected')
end
vim.bo.filetype = 'tracker_csv'
vim.cmd('runtime ftplugin/tracker_csv.lua')
vim.api.nvim_buf_set_lines(0, 0, -1, false, { '00c4 ;01', '00c4 ;02', '00c4 ;03' })
vim.api.nvim_win_set_cursor(0, { 1, 2 })
local keys = vim.api.nvim_replace_termcodes('vjjg<C-a>', true, false, true)
vim.api.nvim_feedkeys(keys, 'xt', false)
local lines = vim.api.nvim_buf_get_lines(0, 0, -1, false)
assert(lines[2]:find('00c#4', 1, true), 'Visual increment missed second row')
assert(lines[3]:find('00d4', 1, true), 'Visual increment missed third row')
print('Standalone tracker files: passed')
vim.cmd('qa!')
