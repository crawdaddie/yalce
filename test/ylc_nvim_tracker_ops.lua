local root = vim.env.YLC_REPO_ROOT or vim.fn.getcwd()
local plugin = root .. '/dev/nvim/tracker_csv.nvim'
vim.opt.rtp:append(plugin)
local tracker = require('tracker_csv')
local scope = require('tracker_scope')
vim.bo.filetype = 'ylc'
local original = {
  'let before = 12;',
  'let pat = `# tracker-csv',
  '00c4 ;01 m80',
  '00c4 ;02 m80',
  '00c4 ;03 m80',
  '`;',
  'let other = `# tracker-csv',
  '09 ;08',
  '`;',
  'let plain = `',
  '# tracker-csv',
  '00c4 ;01',
  '`;',
  'let after = 42;',
}
local function reset(row, col)
  vim.api.nvim_buf_set_lines(0, 0, -1, false, original)
  vim.api.nvim_win_set_cursor(0, { row or 3, col or 0 })
end
local function line(row)
  return vim.api.nvim_buf_get_lines(0, row - 1, row, false)[1]
end
local function protected()
  for _, row in ipairs({ 1, 2, 6, 7, 8, 9, 10, 11, 12, 13, 14 }) do
    assert(line(row) == original[row], 'Changed protected row ' .. row)
  end
end
reset()
assert(#scope.ranges() == 2)
tracker.align(true)
protected()
tracker.unalign()
protected()
tracker.toggle()
protected()
reset()
tracker.move_cell(-1)
assert(line(3) == original[3], 'Moved into opening delimiter')
reset(5)
tracker.move_cell(1)
assert(line(5) == original[5], 'Moved into closing delimiter')
reset(3, 6)
tracker.move_cell(1)
assert(line(3):find('02 m80', 1, true))
assert(line(4):find('01 m80', 1, true))
protected()
reset(3, 2)
tracker.adjust(1)
assert(line(3):find('00c#4', 1, true))
protected()
reset(3, 6)
tracker.clear_cell()
assert(not line(3):find('m80', 1, true))
protected()
reset()
vim.fn.setpos("'<", { 0, 3, 3, 0 })
vim.fn.setpos("'>", { 0, 5, 3, 0 })
tracker.adjust_visual(1)
assert(line(4):find('00c#4', 1, true))
assert(line(5):find('00d4', 1, true))
protected()
reset()
vim.fn.setpos("'<", { 0, 3, 3, 0 })
vim.fn.setpos("'>", { 0, 8, 3, 0 })
tracker.adjust_visual(1)
assert(vim.deep_equal(vim.api.nvim_buf_get_lines(0, 0, -1, false), original))

-- Exercise actual mappings, including native fallbacks and visual marks.
vim.cmd('runtime after/ftplugin/ylc.lua')
local function keys(text)
  vim.api.nvim_feedkeys(vim.api.nvim_replace_termcodes(text, true, false, true), 'xt', false)
end
reset(3, 2)
keys('<C-a>')
assert(line(3):find('00c#4', 1, true))
protected()
reset(3, 2)
keys('vjjg<C-a>')
assert(line(4):find('00c#4', 1, true))
assert(line(5):find('00d4', 1, true))
protected()
reset(3)
keys('dd')
assert(line(3) == '' and vim.api.nvim_buf_line_count(0) == #original)
protected()
reset(1, 13)
keys('<C-a>')
assert(line(1) == 'let before = 13;')
reset(1)
keys('dd')
assert(vim.api.nvim_buf_line_count(0) == #original - 1)
reset(1)
tracker.align(true)
tracker.adjust(1)
tracker.clear_cell()
tracker.move_cell(1)
assert(vim.deep_equal(vim.api.nvim_buf_get_lines(0, 0, -1, false), original))

-- Standalone CSV still formats the entire buffer.
vim.bo.filetype = 'tracker_csv'
vim.api.nvim_buf_set_lines(0, 0, -1, false, { '00c4;01', '02;03' })
tracker.align(true)
assert(line(2) == '02   ;03')
print('Inline tracker operations: passed')
vim.cmd('qa!')
