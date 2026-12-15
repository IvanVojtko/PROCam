// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
.pragma library

// Wi-Fi network QR codes: "WIFI:T:WPA;S:<name>;P:<password>;H:true;;"
// (the format phones and routers print; fields in any order, \ escapes
// ; , : " and \ in values). parse() returns null for anything else.

function _unquote(value) {
    // Some generators put the name or password in double quotes.
    if (value.length >= 2 && value.charAt(0) === '"' && value.charAt(value.length - 1) === '"')
        return value.substring(1, value.length - 1)
    return value
}

function _fields(text) {
    if (typeof text !== "string" || !/^WIFI:/i.test(text))
        return null
    var fields = {}
    var i = 5
    while (i < text.length) {
        // Field name up to ':'; whitespace and line breaks between fields are ignored.
        var colon = text.indexOf(":", i)
        if (colon < 0) break
        var key = text.substring(i, colon).replace(/^\s+/, "").toUpperCase()
        if (key === "") break
        var value = ""
        var escaped = false
        var j = colon + 1
        for (; j < text.length; ++j) {
            var c = text.charAt(j)
            if (c === "\\" && j + 1 < text.length) {
                value += text.charAt(++j)
                escaped = true
            } else if (c === ";") {
                break
            } else {
                value += c
            }
        }
        if (!(key in fields))
            fields[key] = escaped ? value : _unquote(value)
        i = j + 1
        // ";;" ends the code.
        if (text.charAt(i) === ";") break
    }
    return fields
}

// Kinds: "none", "wep", "wpa" (WPA/WPA2 personal), "sae" (WPA3 personal),
// "eap" (enterprise).
function _kind(type, password) {
    var t = (type || "").toUpperCase().replace(/\s+/g, "")
    if (t === "") return password !== "" ? "wpa" : "none"
    if (t === "NOPASS" || t === "NONE" || t === "OPEN") return "none"
    if (t === "WEP") return "wep"
    if (t.indexOf("EAP") >= 0) return "eap"
    if (t === "SAE" || t === "WPA3") return "sae"
    if (t.indexOf("WPA") === 0 || t === "PSK") return "wpa"
    return ""
}

function parse(text) {
    var f = _fields(text)
    if (!f || !f.S)
        return null
    var password = f.P || ""
    var kind = _kind(f.T, password)
    if (kind === "")
        return null
    if (kind === "none")
        password = ""
    var hidden = /^(true|1|yes)$/i.test(f.H || "")
    return {
        ssid: f.S,
        password: password,
        kind: kind,
        hidden: hidden,
        eapMethod: (f.E || "").toUpperCase(),
        identity: f.I || "",
        anonymousIdentity: f.A || "",
        phase2: (f.PH2 || "").toUpperCase()
    }
}

function isWifi(text) {
    return parse(text) !== null
}

// Connman security for the network. visibleSecurity is the security type
// (Connman NetworkService.securityType: 1 none, 2 wep, 3 psk, 4 ieee8021x,
// 5 psksae, 6 sae) of a scanned network with the same name, 0 if none was
// found: a WPA2/WPA3 router (psksae) must be added as such, or Connman
// makes a second, never-seen "psk" network for it.
function connmanSecurity(network, visibleSecurity) {
    var visible = ["", "none", "wep", "psk", "ieee8021x", "psksae", "sae"][visibleSecurity || 0] || ""
    var own = { none: "none", wep: "wep", wpa: "psk", sae: "sae", eap: "ieee8021x" }[network.kind]
    var password = { psk: 1, psksae: 1, sae: 1 }
    if (visible !== "" && (visible === own || (password[visible] && password[own])))
        return visible
    return own
}

// Whether ProCam sets the network up itself (enterprise networks need
// certificates; those go to Settings).
function canConnect(network) {
    return network !== null && network.kind !== "eap"
}

// Settings for Connman NetworkManager.createServiceSync(), the same keys
// Settings' "Add network" dialog sends.
function connmanSettings(network, security) {
    var settings = {
        "Name": network.ssid,
        "Security": security,
        "AutoConnect": "true"
    }
    if (security !== "none")
        settings.Passphrase = network.password
    if (network.hidden)
        settings.Hidden = "true"
    return settings
}
