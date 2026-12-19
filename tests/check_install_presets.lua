-- GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
-- Exercise both menu inventories without loading Resolve.
local script = assert(arg[1])
local host = {}
resolve = host
local deliver, quick, imports, flags, busy, fail, disabled, messages
local getenv = os.getenv
local variable = "ProgramW6432"
os.getenv = function(key) if key == variable then return "D:\\Program Files" end end
local base = "D:\\Program Files\\Filmkorn\\Decoder\\"
local expectedFolder = base .. "Deliver\\"
local projects, studio, added
local function reset()
    projects, studio, added = {{Name = "Personal"}, __flags = 3}, false, 0
    deliver, quick = {"fk HDR", "Personal", __flags = 4194304}, {"fk HDR", __flags = 4194304}
    imports, flags, busy, fail, disabled, messages = 0, 0, false, nil, nil, {}
end
local function run()
    local original = print
    print = function(line) table.insert(messages, line) end
    dofile(script)
    print = original
end
function host:IsStudio() return studio end
function host:GetProjectSettingsPresetList() return projects end
function host:ImportProjectSettingsPreset(path, name)
    local prefix = studio and "Studio - " or "Free - "
    assert(path == base .. "Project Settings\\" .. prefix .. name:gsub(" • ", " - ") .. ".preset")
    local large = studio and name:find("4K")
    table.insert(projects, {Name = name, Width = large and 4056 or 2028, Height = large and 3040 or 1520})
    added = added + 1
    return true
end
function host:GetProjectManager() return self end
function host:GetCurrentProject() return self end
function host:IsRenderingInProgress() return busy end
function host:GetRenderPresetList() return deliver end
function host:GetQuickExportRenderPresets() return quick end
function host:ImportRenderPreset(path)
    local name = assert(path:match("([^/\\]+)%.xml$"))
    if expectedFolder then assert(path == expectedFolder .. name .. ".xml") end
    if name == fail then return false end
    imports = imports + 1
    table.insert(deliver, name)
    return true
end
function host:SetQuickExportEnabledForRenderPreset(name, on)
    assert(on)
    flags = flags + 1
    if name ~= disabled then table.insert(quick, name) end
    return true
end
reset()
run()
run()
assert(imports == 4 and flags == 4 and #deliver == 6 and #quick == 5)
assert(deliver[1] == "fk HDR" and deliver[2] == "Personal")
for i, suffix in ipairs({"SDR","HDR","SDR Master","HDR Master"}) do
    assert(deliver[i+2] == "Filmkorn " .. suffix and quick[i+1] == deliver[i+2])
end
reset()
table.insert(deliver, "Filmkorn HDR")
table.insert(deliver, "filmkorn sdr")
run()
assert(imports == 2 and flags == 3 and messages[1]:find("conflicting"))
reset()
fail, disabled = "Filmkorn SDR", "Filmkorn SDR Master"
run()
assert(imports == 3 and flags == 3 and #quick == 3 and messages[3]:find("Available in Deliver"))
fail, disabled = nil, nil
run()
assert(imports == 4 and flags == 5 and #quick == 5)
reset()
local enable = host.SetQuickExportEnabledForRenderPreset
host.SetQuickExportEnabledForRenderPreset = nil
run()
assert(imports == 4 and flags == 0 and messages[4]:find("Available in Deliver"))
host.SetQuickExportEnabledForRenderPreset = enable
reset()
busy = true
run()
assert(imports == 0 and added == 0 and messages[1]:find("rendering"))
reset()
deliver = nil
run()
assert(imports == 0 and flags == 0 and messages[1]:find("list the presets"))
local originalPackage = package
package = nil
for _, edition in ipairs({"Free", "Studio"}) do
    reset()
    studio = edition == "Studio"
    variable = studio and "ProgramW6432" or "ProgramFiles"
    run()
    run()
    assert(imports == 4 and flags == 4 and added == 8 and #projects == 9)
    assert(#messages == 24 and messages[24]:find("Kept existing"))
    local seen = {}
    for i = 2, 9 do
        local name = projects[i].Name
        assert(not seen[name])
        seen[name] = true
    end
    for _, fps in ipairs({18, 24}) do
        for _, size in ipairs({"2K", "4K"}) do
            local prefix = "Filmkorn-Scan • " .. fps .. " fps " .. size .. " • "
            assert(seen[prefix .. "SDR"] and seen[prefix .. (studio and "SDR + HDR" or "HDR")])
        end
    end
    table.remove(deliver, 3)
    projects[2].Width = 100
    projects[3].Name = projects[3].Name:lower()
    run()
    assert(imports == 5 and added == 8 and messages[29]:find("frame size") and messages[30]:find("conflicting"))
end
reset()
host.GetProjectSettingsPresetList = nil
run()
assert(imports == 4 and added == 0 and messages[5]:find("stopped"))
package, os.getenv = originalPackage, getenv
print("Preset setup passed for Free and Studio, including repeat runs, conflicts, failed imports and missing APIs.")
