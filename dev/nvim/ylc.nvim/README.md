# ylc.nvim

Neovim plugin for running `ylc <current-file> -i` in a side terminal and sending code snippets to that process over stdin.

## Features

- `:YlcOpen` starts a YLC REPL for the current file in a vertical split
- `:YlcOpen` starts notebook mode automatically for `.ylcnb` buffers or buffers containing `#%%`
- `:YlcOpenKitty` starts YLC in an external Kitty window and sends snippets via Kitty remote control
- `:YlcOpenDebug` starts `ylc` under `lldb`, runs it automatically, and uses the same input send path as normal mode
- `:YlcReload` restarts the plugin-managed YLC job if one is open, otherwise starts one
- `:YlcKill` runs `pkill -x ylc` across all sessions, leaving `ylc_lsp_server` running
- `:YlcRecordStart` records the main output through `Record.main ()`
- `:YlcRecordStop` calls `Record.stop ()`; the worker finishes the file asynchronously
- `:YlcSaveBlob` calls `save_blob ()` in the running YLC session
- `<C-CR>` / `<D-CR>` in normal mode prefers a parenthesized block, then the current notebook cell or LSP `selectionRange`
- `<C-CR>` / `<D-CR>` in visual mode sends the current selection
- `gd` runs deduped YLC go-to-definition
- `<leader>yo` runs `:YlcReload`
- blank lines are ignored in normal mode
- `:YlcRestart`, `:YlcStop`, `:YlcDefinition`, `:YlcSelectNode`, `:YlcSendNode`, `:YlcSendParagraph`, `:YlcSendLine`, and `:YlcSendBuffer`

Use a standalone `#%%` to end the prelude: opening the file runs only the code
above it. Ctrl+Enter selects and sends an enclosing top-level `(…)` block;
otherwise it sends the current cell.

Recording commands import `libs/audio_jit/Record` automatically. Files go to
`/tmp/ylc-recording-*.wav`; `Record.path ()` returns the current file path.

## Install

Example with `lazy.nvim`:

```lua
{
  dir = "/home/adam/projects/yalce/dev/nvim/ylc.nvim",
  config = function()
    require("ylc").setup()
  end,
}
```

## Notes

- The plugin assumes `ylc` is on your `$PATH`
- The plugin starts `ylc_lsp_server` automatically for `ylc` buffers and prefers the local binary at `build/tools/ylc_lsp_server`
- `.ylc` and `.ylcnb` buffers are both detected as `ylc` filetype
- Set `vim.g.ylc_disable_default_keymaps = 1` before loading the plugin if you want to define your own mappings
- LSP semantic highlighting links functions to `Function`, types to `Type`, and other identifiers to `Normal` (green, yellow, and white in Everforest). Restart Neovim after rebuilding `make lsp_server`.
- Decorators such as `@Audio` use one keyword color, including `@`.
- Keep `dev/ylc.vim` installed as your syntax file for keywords, literals, and comments. Syntax highlighting also provides the fallback while code has parse errors.
- Configure a custom command or process environment with `require("ylc").setup({ cmd = {...}, env = {...} })`
- Configure debugger launch with `require("ylc").setup({ debugger_cmd = { "lldb" } })`
- Set `close_term_on_successful_exit = false` if you never want the terminal to close automatically

## External Kitty Terminal

For terminal graphics such as `gnuplot`'s `kittycairo` terminal, Neovim's built-in
terminal buffer is not enough because it is a libvterm emulator. Use an external
Kitty window instead:

```vim
:YlcOpenKitty
```

This launches Kitty with remote control enabled for that window and sends code
with `kitty @ send-text`. To make notebook buffers use this backend by default:

```lua
require("ylc").setup({
  notebook_terminal_backend = "kitty",
})
```

To make all YLC sessions use external Kitty:

```lua
require("ylc").setup({
  terminal_backend = "kitty",
})
```

The Kitty backend can be customized:

```lua
require("ylc").setup({
  kitty = {
    cmd = { "kitty" },
    title = "ylc.nvim",
    socket = nil,
    startup_delay_ms = 250,
    extra_args = {},
  },
})
```
