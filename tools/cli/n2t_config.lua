-- Emit one typed value per line for the native CLI, or updated source on request.
local updating = arg[2] == "update"
local lines = {}
local function emit(key, value, kind)
    assert(type(value) == kind, key .. " should be a " .. kind)
    if not updating then lines[#lines + 1] = key .. "=" .. tostring(value) .. "\n" end
end
local function id(value)
    assert(type(value) == "string" and #value <= 63 and value:match("^[a-z][a-z0-9_-]*$"),
           "invalid plugin ID")
    return value
end
local named = {}
for key in ("space tab enter esc backspace delete insert home end left right up down pageup " ..
            "pagedown kpenter kp0 kpplus kpminus"):gmatch("%S+") do named[key] = true end
for i = 1, 12 do named["f" .. i] = true end

local function chord(s, setting)
    local message = "invalid " .. setting
    assert(type(s) == "string", message)
    local mods = {}
    while true do
        local mod, rest = s:match("^(%a+)%+(.*)$")
        if not mod then
            mod, rest = s:match("^([CcMm])%-(.*)$")
            if not mod then break end
            mod = mod:lower() == "c" and "ctrl" or "alt"
        end
        mod = mod:lower()
        assert((mod == "ctrl" or mod == "alt" or mod == "shift" or mod == "super")
               and not mods[mod], message)
        mods[mod], s = true, rest
    end
    assert(named[s:lower()] or s:match("^[a-zA-Z0-9/?=-]$"), message)
    if s:match("^[A-Z?]$") then mods.shift = true end
    local key = s == "?" and "/" or s:lower()
    for _, mod in ipairs({"ctrl", "alt", "shift", "super"}) do
        if mods[mod] then key = mod .. "+" .. key end
    end
    return key
end

local function mapping(name, value)
    assert(type(name) == "string" and #name < 128 and name:find("%.") and
           name ~= "desktop.leader", "invalid mappings ID")
    local first = true
    for part in (name .. "."):gmatch("(.-)%.") do
        if first or not part:match("^[0-9]$") then id(part) end
        first = false
    end
    local setting = "mappings." .. name
    if value == false or value == "" then return emit(setting, "", "string") end
    if type(value) ~= "table" then value = {value} end
    local count, seen = 0, {}
    for _ in pairs(value) do count = count + 1 end
    assert(count > 0 and count <= 16, "invalid " .. setting)
    for i = 1, count do
        local entry = setting .. "[" .. i .. "]"
        local key = chord(value[i], entry)
        assert(not seen[key], "duplicate " .. entry)
        seen[key] = true
        emit(setting, value[i], "string")
    end
end

local function background_fps(key, fps)
    if fps == false then return emit(key, "false", "string") end
    assert(type(fps) == "number" and fps >= 0 and fps <= 60 and fps % 1 == 0, "invalid " .. key)
    emit(key, string.format("%.0f", fps), "string")
end

local function color(key, value)
    local hex = type(value) == "string" and value:match("^#?(%x+)$")
    assert(hex and (#hex == 6 or #hex == 8), "invalid " .. key)
    return hex:lower() .. (#hex == 6 and "ff" or "")
end

local color_slots = {
    tabs = "bg active_bg inactive_bg fg inactive_fg indicator border pin readonly_badge",
    term = "bg fg cursor selection_bg selection_fg palette",
    picker = "bg fg muted selected_bg selected_fg accent cursor pin status_bg",
    gui = "bg fg accent status_bg status_fg readonly_badge",
}

local function pixels(setting, v)
    assert(type(v) == "number" and v >= 0 and v % 1 == 0, "invalid " .. setting)
    -- Grid dimensions are 16-bit, including the maximum strip height.
    emit(setting, string.format("%.0f", math.min(v, 65535)), "string")
end

local function valid_utf8(s)
    local i = 1
    while i <= #s do
        local lead = s:byte(i)
        local width
        if lead < 0x80 then width = 1
        elseif lead < 0xC2 then return false
        elseif lead <= 0xDF then width = 2
        elseif lead <= 0xEF then width = 3
        elseif lead <= 0xF4 then width = 4
        else return false end
        for j = i + 1, i + width - 1 do
            local b = s:byte(j)
            if not b or b < 0x80 or b > 0xBF then return false end
        end
        -- Exclude overlong encodings, surrogates and values above U+10FFFF.
        local second = s:byte(i + 1)
        if (lead == 0xE0 and second < 0xA0) or (lead == 0xED and second >= 0xA0) or
           (lead == 0xF0 and second < 0x90) or (lead == 0xF4 and second >= 0x90) then
            return false
        end
        i = i + width
    end
    return true
end

local function plugin_colors(plugin, values)
    local key = plugin .. ".colors"
    assert(type(values) == "table", key .. " should be a table")
    local allowed, entries = {}, {}
    for name in color_slots[plugin]:gmatch("%S+") do allowed[name] = true end
    for name, value in pairs(values) do
        local field = key .. "." .. tostring(name)
        assert(allowed[name], "unknown " .. field)
        if name == "palette" then
            assert(type(value) == "table", field .. " should be a table")
            local start = value[0] ~= nil and 0 or 1
            for i in pairs(value) do
                assert(type(i) == "number" and i % 1 == 0 and i >= start and i < start + 16,
                       "invalid " .. field .. " index")
            end
            for i = 0, 15 do
                local entry = field .. "[" .. (start + i) .. "]"
                entries[#entries + 1] = "palette" .. i .. "=" .. color(entry, value[start + i])
            end
        else
            entries[#entries + 1] = name .. "=" .. color(field, value)
        end
    end
    table.sort(entries)
    emit(key, table.concat(entries, ","), "string")
end

local function text(s)
    return type(s) == "string" and s ~= "" and not s:find("%c")
end

local function app(key, value)
    id(key)
    assert(type(value) == "table", "expected a table")
    local short = value.cmd == nil
    if not short then
        local fields = {backend=true, cmd=true, name=true, env=true, persistent=true, reuse=true, width=true, height=true, background_fps=true}
        for k in pairs(value) do assert(fields[k], "invalid app field") end
    end
    local cmd = short and value or value.cmd
    assert(type(cmd) == "table" and #cmd > 0, "missing command")
    for k in pairs(cmd) do
        assert(type(k) == "number" and k % 1 == 0 and k >= 1 and k <= #cmd, "invalid cmd")
    end
    for i = 1, #cmd do assert(text(cmd[i]), "invalid command argument") end
    local name = short and key:gsub("^.", string.upper) or value.name
    if name == nil then name = key end
    assert(text(name), "invalid name")
    local prefix = "apps." .. key .. "."
    local backend = value.backend
    if backend == nil then backend = "wl" end
    assert(backend == "wl" or backend == "x11", "invalid backend")
    emit(prefix .. "backend", backend, "string")
    emit(prefix .. "name", name, "string")
    for _, arg in ipairs(cmd) do emit(prefix .. "cmd", arg, "string") end
    if value.persistent ~= nil then emit(prefix .. "persistent", value.persistent, "boolean") end
    emit(prefix .. "reuse", value.reuse or false, "boolean")
    for _, field in ipairs({"width", "height"}) do
        local n = value[field]
        if n ~= nil then
            assert(type(n) == "number" and n > 0 and n <= 32767 and n % 1 == 0, "invalid " .. field)
            emit(prefix .. field, string.format("%.0f", n), "string")
        end
    end
    if value.background_fps ~= nil then
        background_fps(prefix .. "background_fps", value.background_fps)
    end
    if value.env ~= nil then
        assert(type(value.env) == "table", "invalid env")
        for k, v in pairs(value.env) do
            assert(text(k) and not k:find("=") and (v == "" or text(v)), "invalid env entry")
            emit(prefix .. "env." .. k, v, "string")
        end
    end
end

local function validate(key, value)
    if key == "apps" then
        if updating then
            assert(type(value) == "table", "apps should be a table")
            for k, v in pairs(value) do app(k, v) end
        elseif type(value) ~= "table" then
            io.stderr:write("n2t: apps should be a table\n")
        else
            for k, v in pairs(value) do
                local start = #lines
                local ok, err = pcall(app, k, v)
                if not ok then
                    for i = #lines, start + 1, -1 do lines[i] = nil end
                    io.stderr:write("n2t: skipping apps.", tostring(k), ": ", err, "\n")
                end
            end
        end
    elseif key == "persistent" then
        assert(type(value) == "table", "persistent should be a table of program defaults")
        for program, enabled in pairs(value) do
            id(program)
            emit("persistent." .. program, enabled, "boolean")
        end
    elseif key == "plugin_overrides" then
        assert(type(value) == "table", "plugin_overrides should be a table")
        for program, tier in pairs(value) do
            assert(tier == "standard" or tier == "user", "invalid plugin tier")
            emit("plugin_overrides." .. id(program), tier, "string")
        end
    elseif key == "viewer" then
        emit(key, id(value), "string")
    elseif key == "desktop" then
        local slots = {picker=true, overview=true, tabs=true, commands=true}
        assert(type(value) == "table", "desktop should be a table")
        for slot, program in pairs(value) do
            assert(slots[slot], "invalid desktop slot")
            emit("desktop." .. slot, id(program), "string")
        end
    elseif key == "folder_roots" then
        assert(type(value) == "table", "folder_roots should be an array of strings")
        local count = 0
        for _ in pairs(value) do count = count + 1 end
        emit(key, "", "string")
        for i = 1, count do
            local root = value[i]
            assert(text(root), "invalid folder_roots entry")
            if updating then
                assert(root == "~" or root:match("^~/") or root:match("^/"),
                       "expected an absolute or ~/ path in folder_roots")
            end
            emit("folder_root", root, "string")
        end
    elseif key == "theme" then
        assert(type(value) == "table", "theme should be a table")
        local slots = {bg=true, fg=true, cursor=true, border=true, accent=true, selection=true,
                       status_bg=true, status_fg=true, tab_bg=true, tab_active=true,
                       tab_inactive=true, tab_fg=true, tab_pin=true}
        local seen = {}
        for name, v in pairs(value) do
            local k = tostring(name):lower()
            assert(slots[k] or k:match("^base0%x$"), "unknown theme." .. k)
            assert(not seen[k], "duplicate theme." .. k)
            seen[k] = true
            emit("theme." .. k, color("theme." .. k, v), "string")
        end
    elseif key == "picker" or key == "gui" then
        assert(type(value) == "table", key .. " should be a table")
        for name, v in pairs(value) do
            if key == "picker" and name == "hosts" then
                assert(type(v) == "table", "picker.hosts should be an array of SSH hosts")
                local count, seen = 0, {}
                for _ in pairs(v) do count = count + 1 end
                assert(count <= 32, "too many picker.hosts")
                local alias = "[%w_][%w_.-]*"
                for i = 1, count do
                    local host = v[i]
                    assert(type(host) == "string" and #host <= 255 and
                           (host:match("^" .. alias .. "$") or host:match("^" .. alias .. "@" .. alias .. "$")),
                           "invalid picker.hosts entry")
                    assert(not seen[host], "duplicate picker.hosts entry")
                    seen[host] = true
                end
                emit("picker.hosts", table.concat(v, ","), "string")
            else
                assert(name == "colors", "unknown CLI setting " .. key .. "." .. tostring(name))
                plugin_colors(key, v)
            end
        end
    elseif key == "background_fps" then
        background_fps(key, value)
    elseif key == "window" or key == "tabs" then
        assert(type(value) == "table", key .. " should be a table")
        for name, v in pairs(value) do
            local setting = key .. "." .. tostring(name)
            if setting == "tabs.colors" then
                plugin_colors(key, v)
            elseif setting == "tabs.show_single" then
                emit(setting, v, "boolean")
            elseif setting == "tabs.padding" or setting == "tabs.indicator_height" then
                pixels(setting, v)
            elseif setting == "tabs.pin" then
                assert(type(v) == "string" and #v <= 16 and not v:find("%c") and valid_utf8(v),
                       "invalid " .. setting)
                emit(setting, v, "string")
            elseif setting == "tabs.position" then
                assert(v == "top" or v == "bottom", "invalid " .. setting)
                emit(setting, v, "string")
            else
                assert((name == "height" or setting == "window.width") and
                       type(v) == "number" and v > 0 and v <= 32767 and v % 1 == 0, "invalid " .. setting)
                emit(setting, string.format("%.0f", v), "string")
            end
        end
    elseif key == "term" then
        assert(type(value) == "table", "term should be a table")
        local limits = {scrollback=4294967295, cell_w=65535, cell_h=65535, font_size=256}
        for name, v in pairs(value) do
            local setting = "term." .. tostring(name)
            if name == "colors" then
                plugin_colors(key, v)
            elseif name == "padding" then
                pixels(setting, v)
            elseif limits[name] then
                local min = name == "scrollback" and 0 or 1
                assert(type(v) == "number" and v % 1 == 0 and v >= min and v <= limits[name],
                       "invalid " .. setting)
                emit(setting, string.format("%.0f", v), "string")
            elseif name == "selection" then
                assert(type(v) == "string" and v:match("^%x%x%x%x%x%x/%x%x%x%x%x%x$"),
                       "expected term.selection as RRGGBB/RRGGBB")
                emit(setting, v, "string")
            elseif name == "cursor_style" then
                assert(v == "block" or v == "beam" or v == "bar" or v == "underline", "invalid " .. setting)
                emit(setting, v, "string")
            elseif name == "font_path" or name == "shell" then
                assert(type(v) == "string" and v ~= "" and not v:find("%c"), "invalid " .. setting)
                emit(setting, v, "string")
            elseif name == "hide_mouse" or name == "cursor_blink" or name == "copy_on_select" then
                emit(setting, v, "boolean")
            else
                error("unknown CLI setting " .. setting)
            end
        end
    elseif key == "remote_persistent" or key == "discover_desktop_apps" then
        emit(key, value, "boolean")
    elseif key == "mappings" then
        assert(type(value) == "table", "mappings should be a table")
        local count = 0
        for name, keys in pairs(value) do
            count = count + 1
            assert(count <= 256, "too many mappings")
            mapping(name, keys)
        end
    elseif key == "leader" or key == "prefix" then
        if value == false then value = "" end
        if value ~= "" then chord(value, key) end
        emit(key, value, "string")
    elseif key == "timeout" then
        assert(type(value) == "number" and value >= 0 and value <= 4294967295 and value % 1 == 0,
               "timeout should be a nonnegative integer")
        emit(key, string.format("%.0f", value), "string")
    else
        error("unknown CLI setting " .. tostring(key))
    end
end

if not updating then
    -- Normal loading supports trusted Lua and modules next to the config.
    local dir = arg[1]:match("^(.*/)") or "./"
    local module, init = dir .. "?.lua", dir .. "?/init.lua"
    local paths = {module, init}
    for path in (package.path .. ";"):gmatch("(.-);") do
        if path ~= module and path ~= init then paths[#paths + 1] = path end
    end
    package.path = table.concat(paths, ";")
    local cfg = dofile(arg[1])
    assert(type(cfg) == "table", "expected a returned table")
    for key, value in pairs(cfg) do validate(key, value) end
    return io.write(table.concat(lines))
end

local begin_ref = "-- BEGIN n2t config reference (generated)"
local end_ref = "-- END n2t config reference"

-- Parse data only. Keep the byte after each opening brace so inserts never
-- need to rewrite a field, a separator or a trailing comment.
local function parse(source)
    local pos, layout = 1, {}
    local function long_string()
        local equals = source:match("^%[(=*)%[", pos)
        if not equals then return false end
        local _, last = source:find("]" .. equals .. "]", pos + #equals + 2, true)
        pos = assert(last, "unterminated long string or comment") + 1
        return true
    end
    local ref_start, ref_end
    local function skip()
        while true do
            pos = source:match("^%s*()", pos)
            if source:sub(pos, pos + 1) ~= "--" then return end
            local first = pos
            pos = pos + 2
            if not long_string() then
                pos = source:find("[\r\n]", pos) or #source + 1
                local line = source:sub(first, pos - 1)
                if line == begin_ref then
                    assert(not ref_start, "duplicate config reference")
                    ref_start = first
                elseif line == end_ref then
                    assert(ref_start and not ref_end, "unexpected end of config reference")
                    ref_end = pos
                end
            end
        end
    end
    local function take(pattern)
        skip()
        local token = source:match("^" .. pattern, pos)
        if token then pos = pos + #token end
        return token
    end
    local compile = loadstring or load
    local function scalar()
        skip()
        local first = pos
        local quote = take("['\"]")
        if quote then
            while true do
                pos = assert(source:find("[" .. quote .. "\\]", pos), "unterminated string")
                if source:sub(pos, pos) == quote then break end
                pos = pos + 2
            end
            pos = pos + 1
        elseif not long_string() then
            if take("nil") then return nil end
            if take("false") then return false end
            if take("true") then return true end
            local number = take("[%d.][%w.]*[eEpP][+-]%d+") or take("[%d.][%w.]*")
            return assert(tonumber(number), "expected literal at byte " .. pos)
        end
        -- Only an isolated quoted string reaches Lua's escape decoder.
        return assert(compile("return " .. source:sub(first, pos - 1)))()
    end
    local function literal(depth)
        if not take("{") then return scalar() end
        assert(depth <= 32, "config nested too deeply")
        -- Lua drops nil values, but their keys still count as written.
        local values, keys, index = {}, {}, 0
        layout[values] = {at = pos, keys = keys}
        while not take("}") do
            local key
            if not source:match("^%[=*%[", pos) and take("%[") then
                key = scalar()
                assert(key ~= nil, "nil table key")
                assert(take("%]") and take("="), "expected [key] = value")
            else
                local first = pos
                key = take("[%a_][%w_]*")
                if not key or not take("=") then
                    pos, index = first, index + 1
                    key = index
                end
            end
            assert(not keys[key], "duplicate key " .. tostring(key))
            keys[key] = true
            values[key] = literal(depth + 1)
            if not take("[,;]") then
                assert(take("}"), "expected a literal table at byte " .. pos)
                break
            end
        end
        layout[values].last = pos - 1
        return values
    end
    assert(take("return"), "config update requires a literal returned table")
    local cfg = literal(1)
    assert(type(cfg) == "table", "expected a returned table")
    take(";")
    skip()
    assert(pos > #source, "unexpected text after returned table")
    -- Check Lua syntax (including reserved names) without running the chunk.
    assert(compile(source, "@" .. arg[1]))
    for key, value in pairs(cfg) do validate(key, value) end
    if ref_start then
        assert(ref_start > layout[cfg].last and ref_end, "invalid config reference")
        for line in source:sub(ref_start, ref_end - 1):gmatch("[^\r\n]+") do
            assert(line:sub(1, 2) == "--", "unexpected text in config reference")
        end
    end
    return cfg, layout, ref_start, ref_end
end

local header = assert(io.read("*l"), "missing template length")
assert(header:match("^%d+$"), "invalid template length")
local size, input = tonumber(header), assert(io.read("*a"))
assert(size > 0 and size < #input, "incomplete config update")
local template, source = input:sub(1, size), input:sub(size + 1)
local cfg, layout, ref_start, ref_end = parse(source)
local function normalized(text)
    return text:gsub("\r\n", "\n"):match("^(.*[^\n])")
end
if normalized(source) == normalized(template) then return assert(io.write(source)) end
local defaults, spans = parse(template)

-- Only these fields have the same fallback in an existing file. Never merge
-- starter favorites, inherited colors, launch overrides or array entries.
local fields = {
    root = "leader background_fps discover_desktop_apps " ..
           "folder_roots tabs term picker gui theme apps mappings",
    tabs = "position show_single indicator_height padding colors",
    term = "font_size padding cursor_style cursor_blink copy_on_select hide_mouse colors",
    picker = "hosts colors",
    gui = "colors",
}
defaults.tabs.position = "bottom"
if layout[cfg].keys.prefix then defaults.leader = nil end

local newline = source:match("\r?\n") or source:match("\r") or "\n"
local edits = {}
local function fill(section, current, fallback, indent)
    local added = {}
    local at = current and layout[current].at
    local pad = at and source:match("^[ \t]*\r?\n([ \t]+)[^%s}]", at) or indent .. "    "
    for key in fields[section]:gmatch("%S+") do
        local value = fallback[key]
        local present = current and layout[current].keys[key]
        local text
        if fields[key] and (not present or current[key] ~= nil) then
            text = fill(key, current and current[key], value, pad)
        elseif not present and value ~= nil then
            if key == "folder_roots" then
                local span = spans[value]
                text = template:sub(span.at - 1, span.last):gsub("\r?\n", newline)
            elseif type(value) == "table" then
                text = "{}"
            elseif type(value) == "string" then
                text = string.format("%q", value)
            else
                text = tostring(value)
            end
        end
        if text then added[#added + 1] = newline .. pad .. key .. " = " .. text .. "," end
    end
    local body = table.concat(added)
    if not current then return "{" .. body .. newline .. indent .. "}" end
    if body == "" then return end
    local space, next_char = source:match("^([ \t]*)(.)", at)
    if next_char ~= "\r" and next_char ~= "\n" then
        local align = next_char == "}" and indent or pad
        body = body .. newline .. align:sub(#space + 1)
    end
    edits[#edits + 1] = {at = at, text = body}
end
fill("root", cfg, defaults, "")

-- Keep examples separate from live settings. Even a bare CR ends a Lua
-- line comment, so prefix every physical line of the shared template.
local reference = {begin_ref, "-- Edit the table above using these examples. Updates replace this block."}
local apps = spans[defaults.apps]
for offset, line in template:gmatch("()([^\r\n]+)") do
    -- Keep app examples, excluding the starter favorites and their host paths.
    if offset < apps.at or offset + #line > apps.last or line:match("^%s*%-%-") then
        reference[#reference + 1] = "-- " .. line:gsub("^(%s*)%-%- ?", "%1")
    end
end
reference[#reference + 1] = end_ref
local block = table.concat(reference, newline)
if ref_start then
    source = source:sub(1, ref_start - 1) .. block .. source:sub(ref_end)
else
    source = source .. newline .. block .. newline
end
table.sort(edits, function(a, b) return a.at > b.at end)
for _, edit in ipairs(edits) do
    source = source:sub(1, edit.at - 1) .. edit.text .. source:sub(edit.at)
end
parse(source)
assert(io.write(source))
