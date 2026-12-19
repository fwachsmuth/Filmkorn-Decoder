-- GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
-- Configure a new Resolve Free project before adding the first timeline.
local mode = "SDR"
local function configure()
    local project = resolve:GetProjectManager():GetCurrentProject()
    assert(project and not project:IsRenderingInProgress(), "Open a project that is not rendering.")
    assert(project:GetTimelineCount() == 0, "Start with a project without timelines.")
    local options = {
        -- COLOR SETTINGS
    }
    local before = project:GetSetting()
    local expected = {}
    for key, value in pairs(before) do expected[key] = value end
    for _, setting in ipairs(options) do
        assert(before[setting[1]] ~= nil, "Missing control " .. setting[1])
        expected[setting[1]] = setting[2]
    end
    local function verify(target)
        local actual = project:GetSetting()
        for key, value in pairs(target) do
            if actual[key] ~= value then return key end
        end
    end
    local name = "Filmkorn setup " .. project:GetUniqueId()
    for _, preset in ipairs(project:GetProjectSettingsPresetList()) do
        assert(preset.Name ~= name, "Check the existing backup " .. name)
    end
    assert(project:SaveCurrentProjectSettingsAsNewPreset(name), "Cannot back up the project settings.")
    local ok, err = pcall(function()
        for _, setting in ipairs(options) do
            local key, value = setting[1], setting[2]
            if project:GetSetting()[key] ~= value then
                assert(project:SetSetting(key, value), "Could not set " .. key)
            end
        end
        local changed = verify(expected)
        if changed then error("Unexpected value for " .. changed) end
    end)
    if not ok then
        local restored = project:SetProjectSettingsPreset(name)
        if not restored or verify(before) then
            error(tostring(err) .. ". Check the settings before saving. Backup is " .. name)
        end
    end
    assert(project:DeleteProjectSettingsPreset(name), "Please remove temporary preset " .. name)
    if not ok then error(tostring(err) .. ". Previous settings restored.") end
    print("Filmkorn " .. mode .. " configured. Check Camera RAW before importing footage.")
end
local ok, err = pcall(configure)
if not ok then print("Filmkorn setup stopped. " .. tostring(err)) end
