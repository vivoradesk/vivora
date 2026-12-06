// SPDX-License-Identifier: AGPL-3.0-or-later
// Deferred custom action of the machine MSI (vivora-machine.wxs,
// WriteProvisionedPassword).  Writes ACCESSPASSWORD, handed over as
// CustomActionData, into the locked-down provisioning key that the Vivora
// Host service reads and then clears (src/app/win_service/provisioning.h).
// A Registry-table row would put the value into a verbose install log.
var pw = Session.Property("CustomActionData");
var sh = new ActiveXObject("WScript.Shell");
sh.RegWrite("HKLM\\SOFTWARE\\Vivora\\Provisioning\\AccessPassword", pw, "REG_SZ");
