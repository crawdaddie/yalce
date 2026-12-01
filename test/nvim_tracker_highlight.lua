local root = vim.env.YLC_REPO_ROOT or vim.fn.getcwd()
vim.opt.rtp:append(root .. '/dev/nvim/tracker_csv.nvim')
local tracker = require('tracker_csv')
local namespace = vim.api.nvim_get_namespaces().tracker_csv_columns

vim.bo.filetype = 'ylc'
vim.api.nvim_buf_set_lines(0, 0, -1, false, {
  'let value = 12;',
  'let pattern = `# tracker-csv',
  '00c4 ; 01d4',
  '`;',
  'let plain = `00c4`;',
})
tracker.refresh()
local marks = vim.api.nvim_buf_get_extmarks(0, namespace, 0, -1, {})
assert(#marks > 0, 'Tracker stripes missing')
for _, mark in ipairs(marks) do
  assert(mark[2] == 2, 'Tracker background leaked onto source row ' .. (mark[2] + 1))
end

-- Removing the marker must clear existing stripes.
vim.api.nvim_buf_set_lines(0, 1, 2, false, { 'let pattern = `' })
tracker.refresh()
assert(#vim.api.nvim_buf_get_extmarks(0, namespace, 0, -1, {}) == 0)

vim.bo.filetype = 'tracker_csv'
vim.api.nvim_buf_set_lines(0, 0, -1, false, { '00c4 ; 01d4' })
tracker.refresh()
assert(#vim.api.nvim_buf_get_extmarks(0, namespace, 0, -1, {}) == 2,
  'Standalone tracker stripes changed')
print('Tracker highlight scope: passed')
vim.cmd('qa!')
