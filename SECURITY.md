# Security

Use [GitHub’s private vulnerability report form](https://github.com/v1simple/v1simple/security/advisories/new)
to report a suspected vulnerability to the V1Simple maintainers.

Include your board, the impact, and the smallest safe reproduction. If available,
include the V1Simple firmware version shown at the top of the device's
maintenance Dashboard. Share only the information needed to investigate the
report. Omit credentials, network names, location data, device identifiers, and
full logs, dumps, or settings backups.

The repository declares no support window or response-time promise.

## Current device security model

The maintenance web/API interface is available only after physical entry into
maintenance boot. It is reachable through the device's WPA-protected access
point and, while connected, through its saved-network address. There is no
additional application authentication, so other devices on that LAN can access
it during the maintenance session. Writes on either interface and all requests
over the saved network require a single HTTP `Host` naming the device’s access-point
or current saved-network IPv4 address, optionally with port 80. The access point
accepts captive-portal reads addressed to other names. Mutating requests also require the fixed
`X-V1Simple-Request` request-shape header, which is not authentication. Change
the published default access-point password during first setup. A maintenance
session expires after 10 minutes without UI activity and after 30 minutes at
most.

HTTP-downloaded backups omit access-point and saved-network passwords. Passwords
stored in NVS or local SD recovery data are reversibly obfuscated, not encrypted;
someone with physical access to those files or readable flash can recover them.
The shipped build does not enable Secure Boot, Flash Encryption, or NVS
encryption, so the device must not be treated as secure credential storage.
