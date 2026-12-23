# Updating the firmware TLS trust anchors

`include/bridge_ca_certs.h` contains PEM-encoded public CA certificates used by
the ESP32 to verify outbound HTTPS connections. The bundle is passed to
`WiFiClientSecure::setCACert()` in `src/main.cpp`.

These are **not device-specific certificates**. If another device uses the
same Enphase and Ampee HTTPS services, it normally needs the same trust
anchors. Update the bundle only when an endpoint changes its certificate
chain, a CA is no longer trusted, or you configure a different HTTPS service.

The firmware currently makes public HTTPS requests to:

- `enlighten.enphaseenergy.com` for Enlighten login
- `entrez.enphaseenergy.com` for Envoy token minting
- The host in `AMPEE_PUSH_URL` (the default is `api.ampee.io`)

The Envoy's local HTTPS connection is handled separately and currently uses
`setInsecure()` because Envoy devices commonly use self-signed certificates.
The settings and status web pages are served over HTTP. The self-signed device
certificate instructions in `README.md` do not configure this outbound CA
bundle.

## Trust-anchor selection

Do not create a new self-signed certificate for this header just because you
are deploying another device. A trust anchor must be a CA certificate that
validates the HTTPS server's certificate chain. For public services, obtain
the appropriate root CA certificate from the CA's official site or another
trusted certificate distribution channel. Verify its SHA-256 fingerprint
against an independent trusted source.

The certificate chain returned by a server is useful for identifying its
issuer, but it usually does not include the root CA. Do not blindly copy the
first or last certificate from a server response into the firmware bundle:
the first is commonly the short-lived server certificate, and a root may not
be sent at all. Prefer a long-lived root CA with `CA:TRUE`; avoid pinning
short-lived server certificates or intermediates unless you intentionally
want that maintenance burden.

## Inspect an endpoint's certificate chain on Windows

Install OpenSSL for Windows if `openssl version` is not recognized. In
PowerShell, retrieve each endpoint's presented chain. The empty input closes
OpenSSL's standard input after the handshake:

```powershell
'' | openssl s_client -connect enlighten.enphaseenergy.com:443 `
  -servername enlighten.enphaseenergy.com -showcerts 2>&1 |
  Set-Content -Encoding ascii .\enlighten-chain.txt

'' | openssl s_client -connect entrez.enphaseenergy.com:443 `
  -servername entrez.enphaseenergy.com -showcerts 2>&1 |
  Set-Content -Encoding ascii .\entrez-chain.txt

'' | openssl s_client -connect api.ampee.io:443 `
  -servername api.ampee.io -showcerts 2>&1 |
  Set-Content -Encoding ascii .\ampee-chain.txt
```

For a custom Ampee push URL, use its hostname instead of `api.ampee.io`.
Inspect the chain output and the server's issuer information:

```powershell
Select-String -Path .\enlighten-chain.txt `
  -Pattern 'subject=|issuer=|Verify return code'
```

If needed, split the PEM certificates that the server presented into separate
files for inspection:

```powershell
$chain = Get-Content -Raw .\enlighten-chain.txt
$certificates = [regex]::Matches(
  $chain,
  '-----BEGIN CERTIFICATE-----[\s\S]+?-----END CERTIFICATE-----'
)
for ($i = 0; $i -lt $certificates.Count; $i++) {
  $certificates[$i].Value |
    Set-Content -Encoding ascii ".\enlighten-chain-$i.pem"
}
```

Inspect a candidate certificate:

```powershell
openssl x509 -in .\candidate-root.pem -noout `
  -subject -issuer -fingerprint -sha256 -dates -ext basicConstraints
```

Confirm that the certificate is the correct trusted root using the CA's
authoritative materials, not only the chain fetched over the network. The
subject and issuer being identical is a useful clue for a self-signed root,
but is not sufficient proof of trust.

## Update `bridge_ca_certs.h`

Keep all roots needed by the configured public HTTPS endpoints in the
null-terminated PEM bundle. Do not remove an existing root until you have
verified that no configured service still chains to it.

1. Open `include/bridge_ca_certs.h`.
2. Replace or append the verified root certificate PEM blocks inside
   `kBridgeRootCertificates`. Include each complete
   `-----BEGIN CERTIFICATE-----` through `-----END CERTIFICATE-----` block.
3. Keep the existing raw-string delimiters (`R"PEM(` and `)PEM"`) intact.
   The certificates are public data; never put a private key, API key, or
   account credential in this header.
4. Build the firmware:

   ```powershell
   platformio run
   ```

5. Test the device with its configured endpoints and synchronized clock.
   Check the serial log for TLS errors, and confirm Enlighten login/token
   retrieval and an Ampee push. If a provider rotates its CA chain, repeat
   the verification process and update the bundle.

If a new device still uses the same public services, no new trust anchor is
needed. If a custom server is under your control, you may operate a private CA
and add its verified root here, but the server must present a certificate
issued by that CA and the firmware must continue to verify the chain.
