# -*- mode: sh -*-
# SPDX-FileCopyrightText: 2026 ProCam Contributors
# SPDX-License-Identifier: BSD-3-Clause

# Added by Sailjail to ProCam's sandbox (procam.desktop): ProCam may ask its
# Wi-Fi helper (procam-wifi) to connect to a network from a QR code. That is
# ProCam's only way to the network setup; it has no Connman access itself.
dbus-user.call com.procam.wifi=com.procam.wifi.Connect@/com/procam/wifi
