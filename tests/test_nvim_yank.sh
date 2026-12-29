#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
root=$(mktemp -d "${TMPDIR:-$HOME}/n2t-yank.XXXXXXXX")
trap 'rm -rf -- "$root"' EXIT
printf 'old\n' > "$root/clipboard"
cat > "$root/wl-copy" <<'SH'
#!/bin/sh
set -eu
cat > "$HOME/input"
touch "$HOME/started"
while [ ! -e "$HOME/release" ] && [ -d "$HOME" ]; do sleep .01; done
if [ -e "$HOME/fail" ]; then rm "$HOME/fail"; exit 1; fi
mv "$HOME/input" "$HOME/clipboard"
SH
printf '%s\n' '#!/bin/sh' 'cat "$HOME/clipboard"' > "$root/wl-paste"
chmod +x "$root"/wl-*
cat > "$root/test.lua" <<'LUA'
local yanks = {}
require('vim.ui.clipboard.osc52').copy = function()
  return function(lines) table.insert(yanks, lines) end
end
vim.o.clipboard = 'unnamedplus'
dofile('contrib/nvim-yank.lua')
vim.api.nvim_buf_set_lines(0, 0, -1, false, {'first', 'second'})
vim.cmd('normal! "+dd"+p')
local got = vim.api.nvim_buf_get_lines(0, 0, -1, false)
assert(vim.deep_equal(got, {'second', 'first'}), vim.inspect(got))
assert(vim.wait(2000, function() return vim.fn.filereadable(vim.env.HOME .. '/started') == 1 end))
assert(vim.fn.getreg('+') == 'first\n')
vim.fn.setreg('+', 'latest', 'v')
vim.fn.feedkeys('yy', 'nx')
vim.cmd('normal! "+yy')
assert(vim.deep_equal(yanks, {{'first', ''}, {'first', ''}}), vim.inspect(yanks))
yanks = {}
vim.fn.feedkeys('gg0\022jly', 'nx')
vim.fn.feedkeys('gg0\022jl"+y', 'nx')
vim.fn.feedkeys('gg0yl', 'nx')
vim.fn.feedkeys('gg0"ayl', 'nx')
assert(vim.fn.getreg('a') == 's')
assert(vim.deep_equal(yanks, {{'se', 'fi', ''}, {'se', 'fi', ''}, {'s'}}), vim.inspect(yanks))
vim.cmd('normal! G')
assert(vim.fn.getreg('+') == 'latest' and vim.fn.getregtype('+') == 'v')
local file = vim.env.HOME .. '/clipboard'
local warning
vim.notify = function(message, level)
  if level == vim.log.levels.WARN then warning = message end
end
vim.fn.writefile({}, vim.env.HOME .. '/fail')
vim.fn.writefile({}, vim.env.HOME .. '/release')
assert(vim.wait(2000, function() return vim.fn.readfile(file)[1] == 'latest' end))
assert(warning and warning:find('wl-copy failed', 1, true), warning or 'missing wl-copy warning')
vim.fn.writefile({'external'}, file)
assert(vim.wait(2000, function() return vim.fn.getreg('+') == 'external\n' end))
vim.fn.feedkeys('yyp"0p', 'nx')
got = vim.api.nvim_buf_get_lines(0, 0, -1, false)
assert(vim.deep_equal(got, {'second', 'first', 'external', 'first'}), vim.inspect(got))
yanks = {}
vim.api.nvim_buf_set_lines(0, 0, -1, false, {'first', '', 's', ''})
vim.fn.feedkeys('gg0\0223jy', 'nx')
vim.fn.feedkeys('gg0V3jy', 'nx')
assert(vim.deep_equal(yanks, {{'f', '', 's', '', ''}, {'first', '', 's', '', ''}}), vim.inspect(yanks))
assert(vim.fn.getreg('+') == 'external\n')
yanks = {}
vim.keymap.set('n', 'Q', function() vim.cmd('normal! yy') end)
vim.fn.feedkeys('ggQ', 'mx')
assert(vim.wait(2000, function() return vim.fn.readfile(file)[1] == 'first' end))
assert(#yanks == 0, vim.inspect(yanks))
vim.keymap.set('n', 'Q', function() vim.cmd('normal! "+yy') end)
vim.fn.feedkeys('2jQ', 'mx')
assert(vim.deep_equal(yanks, {{'s', ''}}), vim.inspect(yanks))
assert(vim.fn.getreg('+') == 'first\n')
LUA
env -i HOME="$root" TMPDIR="${TMPDIR:-$HOME}" XDG_RUNTIME_DIR="$root" PATH="$root:/usr/bin:/bin" \
    APPIMAGE_EXTRACT_AND_RUN="${APPIMAGE_EXTRACT_AND_RUN-1}" WAYLAND_DISPLAY=mock N2T_SURFACE_ID=1 \
    "$(command -v nvim)" --headless -u NONE -i NONE -l "$root/test.lua"
