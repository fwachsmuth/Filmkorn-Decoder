# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Run from Workspace → Scripts in DaVinci Resolve Studio."""
from hashlib import sha256
from pathlib import Path
import subprocess
import tempfile

PRESETS = {}  # The package builder inserts the Studio names, dimensions and hashes.
EXPORTS = ()
LEGACY = tuple(f"Filmkorn-Scan - {fps}fps - {size}K" for fps in (18, 24) for size in (2, 4))
SOURCE = Path("/Library/Application Support/Filmkorn/Tools/Project Settings")
BACKUPS = Path.home() / "Library/Application Support/Filmkorn/Preset Backups"


def dialog(message, confirm=False):
    buttons = ('buttons {"Cancel", "Continue"} default button "Continue" cancel button "Cancel"'
               if confirm else 'buttons {"OK"} default button "OK"')
    script = f'''on run argv
    activate
    try
        display dialog (item 1 of argv) with title "Install Filmkorn Presets" {buttons}
        return "ok"
    on error number -128
        return "cancel"
    end try
end run'''
    result = subprocess.run(["/usr/bin/osascript", "-e", script, message],
                            check=True, capture_output=True, text=True)
    return result.stdout.strip() == "ok"


def inventory(project):
    rows = project.GetProjectSettingsPresetList()
    if not rows:
        raise RuntimeError("Resolve could not list your project presets. Open a new project and try again.")
    names = {row["Name"]: (row["Width"], row["Height"]) for row in rows}
    if len(names) != len(rows):
        raise RuntimeError("Two presets have the same name. Resolve the duplicate in Project Settings and try again.")
    return names


def check_name(names, name):
    if any(n.casefold() == name.casefold() for n in names):
        raise RuntimeError(f"Please rename the conflicting preset in Project Settings and try again.\n\n{name}")


def add(project, path, name, size):
    check_name(inventory(project), name)
    if not project.ImportProjectSettingsPreset(str(path), name) or inventory(project).get(name) != size:
        raise RuntimeError(f"Resolve could not confirm the imported preset. Check Project Settings.\n\n{name}")


def contains(entries, name):
    if not isinstance(entries, (list, tuple)) or not all(isinstance(n, str) for n in entries):
        raise RuntimeError("Resolve could not list the presets.")
    matches = [n for n in entries if n.casefold() == name.casefold()]
    if matches and matches != [name]:
        raise RuntimeError("Check for a conflicting preset name in Resolve.")
    return bool(matches)


def install_exports(host, project):
    issues = []
    for name in EXPORTS:
        try:
            if not contains(project.GetRenderPresetList(), name):
                path = SOURCE.parent / "Deliver" / (name + ".xml")
                if not host.ImportRenderPreset(str(path)) or not contains(project.GetRenderPresetList(), name):
                    raise RuntimeError("Check the XML file and codec support in Deliver.")
        except Exception as error:
            issues.append(f"{name} — {error}")
            continue
        # Resolve can omit working custom shortcuts from its Quick Export list.
        try:
            if not contains(project.GetQuickExportRenderPresets(), name):
                if not project.SetQuickExportEnabledForRenderPreset(name, True):
                    issues.append(f"{name} — Check Quick Export.")
        except Exception:
            issues.append(f"{name} — Available in Deliver. Check Quick Export.")
    if issues:
        return "Check these export presets in Resolve.\n" + "\n".join(issues)
    return "All four export presets are in Deliver. Check the four shortcuts in Quick Export."


def install(host, ask):
    if tuple(host.GetVersion()[:2]) < (21, 1) or not host.IsStudio():
        raise RuntimeError("This command needs Resolve Studio 21.1 or later. For manual import, open Project Settings → ••• → Import Preset… and choose a file from\n" + str(SOURCE))
    project = host.GetProjectManager().GetCurrentProject()
    if not project or project.IsRenderingInProgress():
        raise RuntimeError("Wait for rendering to finish and open a new project before running this command.")
    names = inventory(project)
    if len(PRESETS) != 8 or len(EXPORTS) != 4:
        raise RuntimeError("The preset list is incomplete. Run Filmkorn Decoder Installer again.")
    pending = {}
    for name, (width, height, digest) in PRESETS.items():
        path = SOURCE / (name + ".preset")
        if not path.is_file() or sha256(path.read_bytes()).hexdigest() != digest:
            raise RuntimeError(f"Run Filmkorn Decoder Installer again to restore this file.\n\n{path.name}")
        if name in names:
            if names[name] != (width, height):
                raise RuntimeError(f"A preset with this name has a different frame size. Rename it first.\n\n{name}")
            continue
        check_name(names, name)
        pending[name] = (path, (width, height))

    old = [name for name in LEGACY if name in names]
    if not pending and not old:
        return "Kept all eight project presets.\n\n" + install_exports(host, project)
    prompt = (f"Add {len(pending)} of 8 project presets. Add missing export presets to Deliver and enable "
              "Quick Export for all four. Keep existing settings."
              "\n\nYour current project settings will stay the same.")
    if old:
        prompt += ("\n\nBack up and remove these older presets, including any edits you made to them?\n\n"
                   + "\n".join(old) + f"\n\nResolve will check each backup first. Backups go in {BACKUPS}.")
    if not ask(prompt):
        return None
    if (host.GetProjectManager().GetCurrentProject().GetUniqueId() != project.GetUniqueId()
            or project.IsRenderingInProgress() or inventory(project) != names):
        raise RuntimeError("The project or preset list changed. Run this command again.")
    for name, (path, size) in pending.items():
        add(project, path, name, size)

    summary = (f"Added {len(pending)} project presets. Kept {8 - len(pending)} existing presets."
               "\n\nPress Shift–9 and open the ••• menu. Choose a Filmkorn-Scan preset and select Load Preset before adding media.")
    if old:
        BACKUPS.mkdir(parents=True, exist_ok=True)
        folder = Path(tempfile.mkdtemp(prefix="Studio-", dir=BACKUPS))
        try:
            for name in old:
                path = folder / (name + ".preset")
                if not project.ExportProjectSettingsPreset(name, str(path)) or not path.is_file() or not path.stat().st_size:
                    raise RuntimeError(f"Resolve could not back up {name}.")
            # Check every export through Resolve before removing any original.
            for index, name in enumerate(old):
                alias = f"Filmkorn check {folder.name} {index}"
                add(project, folder / (name + ".preset"), alias, names[name])
                if not project.DeleteProjectSettingsPreset(alias) or alias in inventory(project):
                    raise RuntimeError(f"Remove this temporary entry from Project Settings and try again.\n\n{alias}")
            for name in old:
                if not project.DeleteProjectSettingsPreset(name) or name in inventory(project):
                    raise RuntimeError(f"Resolve could not remove {name}. Check Project Settings.")
        except Exception as error:
            raise RuntimeError(f"{error}\n\nCheck Project Settings before retrying. Backup folder\n{folder}") from error
        summary += f"\n\nRemoved {len(old)} older presets. To restore one, use Import Preset… and choose its backup in\n{folder}"
    return summary + "\n\n" + install_exports(host, project)


if "resolve" in globals():
    try:
        result = install(resolve, lambda message: dialog(message, True))
    except Exception as error:
        result = f"Setup stopped.\n\n{error}"
    if result:
        dialog(result)
