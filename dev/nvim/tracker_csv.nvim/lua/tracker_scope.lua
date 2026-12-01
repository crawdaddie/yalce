local M = {}
local MARKER = '^# tracker%-csv%s*$'

-- Return complete row ranges, excluding string delimiters and source code.
function M.ranges()
  local lines = vim.api.nvim_buf_get_lines(0, 0, -1, false)
  if vim.bo.filetype == 'tracker_csv' then
    return { { 1, #lines } }
  end
  if vim.bo.filetype ~= 'ylc' then
    return {}
  end

  local result = {}
  local quote, first
  for row, line in ipairs(lines) do
    local col = 1
    while col <= #line do
      local char = line:sub(col, col)
      if quote then
        if char == '\\' and quote ~= '`' then
          col = col + 1
        elseif char == quote then
          if first then
            result[#result + 1] = { first, row - 1 }
          end
          quote, first = nil, nil
        end
      elseif char == '#' then
        break
      elseif char == '"' or char == "'" or char == '`' then
        quote = char
        if char == '`' and line:sub(col + 1):match(MARKER) then
          first = row + 1
        end
      end
      col = col + 1
    end
  end
  return result
end

function M.at(row)
  row = row or vim.api.nvim_win_get_cursor(0)[1]
  for _, range in ipairs(M.ranges()) do
    if row >= range[1] and row <= range[2] then
      return range
    end
  end
end

return M
