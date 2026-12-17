// Run with node tests/wifiqr.js. No Qt build required.
const assert = require('assert');
const fs = require('fs');
const vm = require('vm');
const path = require('path');
const w = {};
vm.createContext(w);
vm.runInContext(fs.readFileSync(path.join(__dirname, '../src/capture/WifiQr.js'), 'utf8')
    .replace(/^\.pragma library$/m, ''), w);
const parse = text => JSON.parse(JSON.stringify(w.parse(text)));

// The common form.
let n = parse('WIFI:T:WPA;S:Home Net;P:secret pass;;');
assert.deepStrictEqual([n.ssid, n.password, n.kind, n.hidden], ['Home Net', 'secret pass', 'wpa', false]);
// Any field order, lower-case prefix, hidden flag, trailing line break.
n = parse('wifi:S:Attic;H:true;P:pw;T:WPA;;\n');
assert.deepStrictEqual([n.ssid, n.password, n.kind, n.hidden], ['Attic', 'pw', 'wpa', true]);
// Escapes: ; , : " and \ in values.
n = parse('WIFI:S:a\\;b\\,c\\:d;T:WPA;P:p\\\\q\\"r\\;;;');
assert.strictEqual(n.ssid, 'a;b,c:d');
assert.strictEqual(n.password, 'p\\q"r;');
// Quoted values lose their quotes; escaped quotes stay.
assert.strictEqual(parse('WIFI:S:"Cafe";T:WPA;P:"12345678";;').password, '12345678');
assert.strictEqual(parse('WIFI:S:\\"Cafe\\";T:nopass;;').ssid, '"Cafe"');
// A colon or a URL in the password does not end it.
assert.strictEqual(parse('WIFI:T:WPA;S:x;P:http://a:b;;').password, 'http://a:b');
// Open, WEP, WPA3, enterprise; a missing type means WPA with a password, open without.
assert.strictEqual(parse('WIFI:T:nopass;S:Free;P:;;').kind, 'none');
assert.strictEqual(parse('WIFI:T:nopass;S:Free;P:junk;;').password, '');
assert.strictEqual(parse('WIFI:S:Free;;').kind, 'none');
assert.strictEqual(parse('WIFI:S:x;P:y;;').kind, 'wpa');
assert.strictEqual(parse('WIFI:T:WEP;S:Old;P:0123456789;;').kind, 'wep');
assert.strictEqual(parse('WIFI:T:SAE;S:New;P:pw;;').kind, 'sae');
assert.strictEqual(parse('WIFI:T:WPA2;S:New;P:pw;;').kind, 'wpa');
assert.strictEqual(parse('WIFI:T:WPA;R:1;S:New;P:pw;;').kind, 'wpa');
n = parse('WIFI:T:WPA2-EAP;S:Corp;E:PEAP;PH2:MSCHAPV2;A:anon;I:me;P:pw;;');
assert.deepStrictEqual([n.kind, n.eapMethod, n.phase2, n.identity, n.anonymousIdentity],
                       ['eap', 'PEAP', 'MSCHAPV2', 'me', 'anon']);
assert(!w.canConnect(w.parse('WIFI:T:WPA2-EAP;S:Corp;;')));
assert(w.canConnect(w.parse('WIFI:T:WPA;S:x;P:y;;')));
// Not Wi-Fi codes.
for (const text of ['https://example.com', 'WIFI:', 'WIFI:T:WPA;P:pw;;', 'WIFI:S:x;T:FOO;;', 'xWIFI:S:a;;', ''])
    assert.strictEqual(w.parse(text), null, text);
assert(!w.isWifi('MECARD:N:x;;'));
assert(w.isWifi('WIFI:S:x;T:WPA;P:y;;'));

// ProCam has no network permissions: Connect goes to the Wi-Fi helper
// (wifi/), which holds them in its own sandbox. The lock screen camera
// cannot connect.
const read = rel => fs.readFileSync(path.join(__dirname, '..', rel), 'utf8');
const overlay = read('src/capture/CaptureOverlay.qml');
assert(overlay.includes('WifiQr.parse('));
assert(overlay.includes('extensions.connectWifi('));
assert(overlay.includes('Qt.application.name === "procam"'));
assert(!fs.existsSync(path.join(__dirname, '../src/settings/WifiQrPage.qml')));
assert(!/\bConnman\b/.test(read('procam.desktop')));
assert(!/\bConnman\b/.test(read('procam-lockscreen.desktop')));
assert(!/connman/i.test(read('rpm/procam.spec').split('\n').filter(l => /^Requires:/.test(l)).join('\n')));

// The helper: started over D-Bus by Sailjail, with Privileged (Connman lets
// only that group change the network setup) and ProCam's own Connman
// permissions; nothing that lists services (their properties carry saved
// passwords for privileged callers) or passes RestrictedPropertyChanged.
const helper = read('wifi/procam-wifi.desktop');
assert(/^DBusActivatable=true$/m.test(helper));
assert(/^ExecDBus=\/usr\/bin\/procam-wifi$/m.test(helper));
assert(/^OrganizationName=com\.procam$/m.test(helper) && /^ApplicationName=wifi$/m.test(helper));
const permissions = helper.match(/^Permissions=(.*)$/m)[1].split(';').filter(Boolean);
assert.deepStrictEqual(permissions, ['Privileged', 'ProCamWifiPower', 'ProCamWifiAdd', 'ProCamWifiConnect']);
const rules = permissions.slice(1).map(p => read('wifi/sailjail/' + p + '.permission'))
    .join('\n').split('\n').filter(l => l && !l.startsWith('#'));
assert.deepStrictEqual(rules, [
    'dbus-system.call net.connman=net.connman.Technology.SetProperty@/net/connman/technology/wifi',
    'dbus-system.call net.connman=net.connman.Technology.Scan@/net/connman/technology/wifi',
    'dbus-system.call net.connman=net.connman.Manager.CreateService@/',
    'dbus-system.call net.connman=org.freedesktop.DBus.Introspectable.Introspect@/net/connman/service',
    'dbus-system.call net.connman=net.connman.Service.Connect@/net/connman/service/*',
    'dbus-system.broadcast net.connman=net.connman.Service.PropertyChanged@/net/connman/service/*',
]);
for (const p of permissions.slice(1))
    assert(/^# x-sailjail-description = \S/m.test(read('wifi/sailjail/' + p + '.permission')), p);
// ProCam's profile reaches the helper's Connect and nothing else.
assert.deepStrictEqual(read('wifi/sailjail/procam.profile').split('\n').filter(l => l && !l.startsWith('#')),
                       ['dbus-user.call com.procam.wifi=com.procam.wifi.Connect@/com/procam/wifi']);
