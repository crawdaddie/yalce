local scope = require('tracker_scope')
local tracker = require('tracker_csv')

-- Use native keys outside tracker rows; never remap their fallback recursively.
local function bind(mode, key, action)
  vim.keymap.set(mode, key, function()
    if not scope.at() then return key end
    local prefix = mode == 'x' and '<Esc>' or ''
    return prefix .. '<Cmd>lua require("tracker_csv").' .. action .. '<CR>'
  end, { buffer = true, expr = true, desc = 'Inline tracker: ' .. action })
end

bind('n', 'dd', 'clear_row()')
bind('n', '<A-k>', 'move_cell(-1)')
bind('n', '<A-j>', 'move_cell(1)')
bind('n', '<A-d>', 'clear_cell()')
bind('n', '<C-a>', 'adjust(1)')
bind('n', '<C-x>', 'adjust(-1)')
bind('x', 'g<C-a>', 'adjust_visual(1)')
bind('x', 'g<C-x>', 'adjust_visual(-1)')

-- Refresh stripes without automatically reformatting source strings.
local group = vim.api.nvim_create_augroup('tracker_csv_inline_' .. vim.api.nvim_get_current_buf(), { clear = true })
vim.api.nvim_create_autocmd({ 'BufEnter', 'TextChanged', 'TextChangedI' }, {
  group = group,
  buffer = 0,
  callback = tracker.refresh,
})
tracker.refresh()
