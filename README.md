# ESP32 Ampee Pusher

This project was completely generated (with the exception of a couple debug print statements and a couple comments) using GitHub Copilot.  The transcript can be found in copilot-transcript.txt.  It was an experiment in generative coding using the Ampee enphase_bridge.py code as a basis targeting an ESP32-C3 Supermini.  Near the end of the transcript one can see where an updated section of the Python script was used to update the resulting C++ code to handle battery measurements.

Visit https://www.ampee.io for more details on their solution.

## Using HTTPS 

The solution uses HTTP  rather than HTTPS.  If you want to make changes to use HTTPS, the following are instructions for generating a self signed certificate (also written by Copilot).  

For information regarding trust anchors, refer to [TRUST_ANCHORS.MD](./TRUST_ANCHORS.md).

## Generate a self-signed certificate for a device

These steps generate a unique TLS server certificate and private key for one
device. Run them separately for each device instance. Do not reuse the same
private key across multiple devices.

The commands below use PowerShell and OpenSSL. Install OpenSSL for Windows if
`openssl version` is not recognized.

1. Create a working directory for this device's certificate files:

   ```powershell
   New-Item -ItemType Directory -Force .\device-certificate
   Set-Location .\device-certificate
   ```

2. Create `device-cert.cnf` with a subject alternative name matching the
   hostname or address clients will use to reach this device. The example
   includes the firmware's current mDNS name and the default setup access-point
   address:

   ```powershell
   @'
   [req]
   prompt = no
   distinguished_name = subject
   x509_extensions = extensions

   [subject]
   CN = ampee-pusher.local

   [extensions]
   basicConstraints = critical,CA:false
   keyUsage = critical,digitalSignature,keyEncipherment
   extendedKeyUsage = serverAuth
   subjectAltName = @alt_names

   [alt_names]
   DNS.1 = ampee-pusher.local
   IP.1 = 192.168.4.1
   '@ | Set-Content -Encoding ascii .\device-cert.cnf
   ```

   If this device will use a different mDNS name or a static IP, replace the
   example values. Add a `DNS.2` or `IP.2` entry for each additional name or IP
   address. A DHCP-assigned address can change, so prefer the device's stable
   mDNS name where possible.

3. Generate a 2048-bit RSA key and a self-signed certificate valid for one
   year:

   ```powershell
   openssl req -x509 -newkey rsa:2048 -sha256 -days 365 -nodes `
     -keyout .\device-key.pem `
     -out .\device-cert.pem `
     -config .\device-cert.cnf
   ```

   The key is unencrypted so embedded TLS software can load it without an
   interactive passphrase. Protect it as a secret.

4. Verify the certificate, its names, and the private key:

   ```powershell
   openssl x509 -in .\device-cert.pem -noout -subject -issuer -dates -ext subjectAltName
   openssl pkey -in .\device-key.pem -check -noout
   ```

5. Keep `device-key.pem` private. Do not commit it, publish it, or copy it to
   another device. A client will show a trust warning for a self-signed
   certificate unless that certificate is explicitly trusted on the client.
   Verify its fingerprint through a trusted channel before adding it to a
   client trust store.

## Current firmware certificate behavior

The firmware currently serves its settings and status pages over HTTP on port
80. It does not load `device-cert.pem` or `device-key.pem`; generating them
alone does not enable HTTPS. HTTPS support would need to be added to the
firmware before these files can be used as the device's server identity.

`include/bridge_ca_certs.h` serves a different purpose: it contains public CA
trust anchors used to verify HTTPS connections to Enphase and Ampee. 

*Do not replace those trust anchors with this device's self-signed certificate.*
