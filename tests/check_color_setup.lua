-- GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
-- Run with the directory containing the generated Free scripts.
local project = {}
local settings, presets, count, rendering, fail
local function copy(t)
    local result = {}
    for key, value in pairs(t) do result[key] = value end
    return result
end
resolve = project
function project:GetProjectManager() return self end
function project:GetCurrentProject() return self end
function project:GetUniqueId() return "test" end
function project:GetSetting() return copy(settings) end
function project:SetSetting(k,v)
    if k == fail then return false end
    settings[k] = v
    return true
end
function project:IsRenderingInProgress() return rendering end
function project:GetTimelineCount() return count end
function project:GetProjectSettingsPresetList() return {} end
function project:SaveCurrentProjectSettingsAsNewPreset(name)
    presets[name] = self:GetSetting()
    return true
end
function project:SetProjectSettingsPreset(name)
    settings = copy(presets[name])
    return true
end
function project:DeleteProjectSettingsPreset(name)
    presets[name] = nil
    return true
end
local function run(mode)
    dofile(arg[1] .. "/Filmkorn Decoder - " .. mode .. ".lua")
    assert(next(presets) == nil)
    assert(settings.timelineResolutionWidth == "2496" and settings.timelineFrameRate == 25)
    assert(settings.unrelated == "keep")
end
local initial = {timelineResolutionWidth="2496", timelineFrameRate=25, unrelated="keep"}
for line in io.lines(arg[1] .. "/Filmkorn Decoder - SDR.lua") do
    local key = line:match('^ +{"(%w+)",')
    if key then initial[key] = "original" end
end
count, rendering, presets, settings = 0, false, {}, copy(initial)
run("SDR")
assert(settings.colorSpaceOutputGamma == "Gamma 2.4" and settings.colorSpaceInputGamma == "Linear")
run("HDR")
assert(settings.colorSpaceOutputGamma == "ST2084 1000 nit" and settings.colorSpaceOutput == "Rec.2020")
assert(settings.colorSpaceTimelineGamma == "DaVinci Intermediate")
settings, fail = copy(initial), "colorSpaceOutputGamma"
run("HDR")
for k,v in pairs(initial) do assert(settings[k] == v) end
count, fail = 1, nil
run("SDR")
assert(settings.colorScienceMode == "original")
print("Free script checks passed.")
