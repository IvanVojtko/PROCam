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

// Connman security: a scanned network of the same name decides between the
// WPA flavours; it does not turn an open code into a password network.
const wpa = w.parse('WIFI:T:WPA;S:x;P:y;;');
assert.strictEqual(w.connmanSecurity(wpa, 0), 'psk');
assert.strictEqual(w.connmanSecurity(wpa, 5), 'psksae');
assert.strictEqual(w.connmanSecurity(wpa, 6), 'sae');
assert.strictEqual(w.connmanSecurity(w.parse('WIFI:T:SAE;S:x;P:y;;'), 0), 'sae');
assert.strictEqual(w.connmanSecurity(w.parse('WIFI:T:SAE;S:x;P:y;;'), 3), 'psk');
assert.strictEqual(w.connmanSecurity(w.parse('WIFI:T:nopass;S:x;;'), 3), 'none');
assert.strictEqual(w.connmanSecurity(wpa, 1), 'psk');
assert.strictEqual(w.connmanSecurity(w.parse('WIFI:T:WEP;S:x;P:y;;'), 2), 'wep');

// Settings for Connman: no passphrase for open networks, Hidden only when set.
assert.deepStrictEqual(JSON.parse(JSON.stringify(w.connmanSettings(wpa, 'psksae'))),
                       { Name: 'x', Security: 'psksae', AutoConnect: 'true', Passphrase: 'y' });
assert.deepStrictEqual(JSON.parse(JSON.stringify(w.connmanSettings(w.parse('WIFI:T:nopass;S:x;H:true;;'), 'none'))),
                       { Name: 'x', Security: 'none', AutoConnect: 'true', Hidden: 'true' });

// The viewfinder chip and the page use the parser; the lock screen camera
// cannot connect.
const overlay = fs.readFileSync(path.join(__dirname, '../src/capture/CaptureOverlay.qml'), 'utf8');
assert(overlay.includes('WifiQr.parse('));
assert(overlay.includes('WifiQrPage.qml'));
const page = fs.readFileSync(path.join(__dirname, '../src/settings/WifiQrPage.qml'), 'utf8');
assert(page.includes('createServiceSync('));
assert(page.includes('Qt.application.name === "procam"'));
const desktop = fs.readFileSync(path.join(__dirname, '../procam.desktop'), 'utf8');
assert(/^Permissions=.*\bConnman\b/m.test(desktop));
const lockDesktop = fs.readFileSync(path.join(__dirname, '../procam-lockscreen.desktop'), 'utf8');
assert(!/\bConnman\b/.test(lockDesktop));
