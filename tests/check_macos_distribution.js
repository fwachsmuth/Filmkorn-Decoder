// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
/* Exercise Installer's embedded version check without changing the installed Resolve. */
const assert = require("node:assert/strict");
const fs = require("node:fs");
const vm = require("node:vm");
const xml = fs.readFileSync(process.argv[2], "utf8");
const id = "com.blackmagic-design.DaVinciResolve";
assert.match(xml, /<installation-check script="checkResolve\(\)"/);
assert.match(xml, /<must-close>\s*<app id="com.blackmagic-design.DaVinciResolve"/);
assert.doesNotMatch(xml, /<readme/);
const script = xml.match(/<!\[CDATA\[([\s\S]*?)\]\]>/)[1];
const standard = "/Applications/DaVinci Resolve/DaVinci Resolve.app";
function check(version, running, message, location = standard) {
    const system = {
        applications: {fromIdentifier(key) {
            assert.equal(key, id);
            return running ? [{BundlePath: location}] : [];
        }},
        files: {bundleAtPath(path) {
            if (version && path === location) return {CFBundleIdentifier:id, CFBundleShortVersionString:version};
            return null;
        }}
    };
    const my = {result:{}};
    const ok = vm.runInNewContext(script + "\ncheckResolve()", {system, my});
    if (message) {
        assert.equal(ok, false);
        assert.equal(my.result.type, "Warn");
        assert.match(my.result.message, message);
    } else {
        assert.equal(ok, true);
    }
    if (running) assert.match(my.result.message, /quit DaVinci Resolve/);
    console.log(version, running ? "running" : "closed", ok ? "OK" : my.result.message);
}
check("20.3.2", false, /20\.3\.2.*untested/);
check("19.0", true, /19\.0.*untested/, "/Other/Resolve.app");
check("21.0", false, /manually/);
check("21.1", false);
check("21.2.1", true, /quit DaVinci Resolve/);
check("21.2.1", false);
check("22.0", false);
check(null, false, /could not determine/);
check("unknown", false, /could not determine/);
