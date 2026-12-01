local root = vim.env.YLC_REPO_ROOT or vim.fn.getcwd()
local ylc = root .. '/dev/nvim/ylc.nvim'
local tracker = root .. '/dev/nvim/tracker_csv.nvim'
vim.opt.rtp:append(ylc)
vim.opt.rtp:append(tracker)
vim.opt.rtp:append(tracker .. '/after')

-- Filetype setup must work without a user syntax file.
vim.cmd('runtime ftplugin/ylc.lua')
assert(vim.bo.commentstring == '# %s', 'YLC commentstring missing')
local mapping = vim.fn.maparg(' /', 'n', false, true)
assert(mapping.buffer == 1 and mapping.expr == 1, 'Missing line-comment mapping')
package.loaded['mini.comment'] = { operator = function() return 'g@' end }
assert(mapping.callback() == 'g@_', 'Space-/ must complete the line motion')

-- Emulate the existing YLC string syntax before loading the extension.
vim.cmd('syntax region ylcFString start=/`/ end=/`/')
vim.b.current_syntax = 'ylc'
vim.cmd('runtime after/syntax/ylc.vim')
vim.api.nvim_buf_set_lines(0, 0, -1, false, {
  'let pat = `# tracker-csv',
  '00c4 m80 ; 01d#4',
  '`;',
  'let plain = `00c4 m80`;',
  'let next = 12;',
})
vim.cmd('syntax sync fromstart')
local function group(row, col)
  return vim.fn.synIDattr(vim.fn.synID(row, col, 1), 'name')
end
assert(group(2, 1) == 'trackerCsvInstrument', group(2, 1))
assert(group(2, 3) == 'trackerCsvMidiNote', group(2, 3))
assert(group(2, 6) == 'trackerCsvCommandId', group(2, 6))
assert(group(2, 7) == 'trackerCsvCommandValue', group(2, 7))
assert(group(4, 14) == 'ylcFString', 'Ordinary strings changed')
assert(group(5, 1) == '', 'Tracker region leaked')
assert(vim.b.current_syntax == 'ylc', 'Outer syntax changed')
print('YLC comments and inline tracker: passed')
vim.cmd('qa!')
