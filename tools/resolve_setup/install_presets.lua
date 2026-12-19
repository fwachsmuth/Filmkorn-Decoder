-- GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
-- Run from Workspace > Scripts with a project open.
local names = {"Filmkorn SDR", "Filmkorn HDR", "Filmkorn SDR Master", "Filmkorn HDR Master"}
local programFiles = os.getenv("ProgramW6432") or os.getenv("ProgramFiles")
local root = programFiles and programFiles .. "\\Filmkorn\\Decoder\\"

local function lookup(list, name)
    assert(type(list) == "table", "Resolve could not list the presets.")
    local found = false
    -- Resolve also stores numeric metadata under __flags.
    for _, entry in ipairs(list) do
        assert(type(entry) == "string", "Check the preset list in Resolve.")
        if entry:lower() == name:lower() then
            assert(not found and entry == name, "Check the conflicting preset in Resolve. No changes made to it.")
            found = true
        end
    end
    return found
end

local function install(project, name)
    local path = root .. "Deliver\\" .. name .. ".xml"
    if not lookup(project:GetRenderPresetList(), name) then
        assert(resolve:ImportRenderPreset(path) and lookup(project:GetRenderPresetList(), name),
               "Check the XML file and codec support in Deliver.")
    end
    -- The Quick Export flag belongs to the existing preset. Never resave the user's render settings.
    local function enabled()
        return lookup(project:GetQuickExportRenderPresets(), name)
    end
    local ok, visible = pcall(function()
        if enabled() then return true end
        project:SetQuickExportEnabledForRenderPreset(name, true)
        return enabled()
    end)
    if ok and visible then return "Deliver and Quick Export" end
    return "Available in Deliver. Check Quick Export in this edition of Resolve."
end

local function projectPreset(project, name)
    local list = project:GetProjectSettingsPresetList()
    assert(type(list) == "table", "Resolve could not list project presets.")
    local found
    for _, row in ipairs(list) do
        if row.Name:lower() == name:lower() then
            assert(not found and row.Name == name, "Check the conflicting name in Project Settings.")
            found = row
        end
    end
    return found
end

local function installProject(project, studio, size, name)
    local row = projectPreset(project, name)
    local added = not row
    if added then
        local edition = studio and "Studio" or "Free"
        local file = edition .. " - " .. name:gsub(" • ", " - ") .. ".preset"
        assert(project:ImportProjectSettingsPreset(root .. "Project Settings\\" .. file, name),
               "Check that you installed the presets for your edition of Resolve.")
        row = projectPreset(project, name)
    end
    local large = studio and size == "4K"
    assert(row and row.Width == (large and 4056 or 2028) and row.Height == (large and 3040 or 1520),
           "Check the frame size in Project Settings.")
    return added and "Added to Project Settings" or "Kept existing project preset"
end

local function report(name, ok, message)
    print(name .. " — " .. (ok and message or "Setup stopped for this preset. " .. tostring(message)))
end

local function setup()
    assert(root, "Could not locate Program Files.")
    local project = resolve:GetProjectManager():GetCurrentProject()
    assert(project and project:IsRenderingInProgress() == false, "Open a project and wait for rendering to finish.")
    for _, name in ipairs(names) do
        report(name, pcall(install, project, name))
    end
    local studio = resolve:IsStudio()
    assert(type(studio) == "boolean", "Could not determine your edition of Resolve.")
    for _, fps in ipairs({18, 24}) do
        for _, size in ipairs({"2K", "4K"}) do
            for _, mode in ipairs({"SDR", studio and "SDR + HDR" or "HDR"}) do
                local name = "Filmkorn-Scan • " .. fps .. " fps " .. size .. " • " .. mode
                report(name, pcall(installProject, project, studio, size, name))
            end
        end
    end
end
local ok, err = pcall(setup)
if not ok then print("Filmkorn preset setup stopped. " .. tostring(err)) end
