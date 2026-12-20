# TLS Verification and Certificate Pinning

## Overview

Live market data connections are protected in two layers:

1. **Certificate chain and hostname verification (always on).** The exchange's certificate must chain to a CA in the system trust store *and* be issued for the host being connected to. TLS 1.2 or newer is required, and only `wss://` endpoints are accepted.
2. **Public-key pinning (opt-in).** If pins are configured for a host, at least one certificate in the verified chain must match a pin, otherwise the connection is refused before anything is sent.

Pinning adds protection against a mis-issued certificate from a trusted CA. It is not needed for the basic guarantee that you are talking to the real exchange; layer 1 provides that.

## Current Configuration

**No pins are built in.** Earlier versions shipped hardcoded leaf-certificate pins for Coinbase, but they were never applied to connections and expired in December 2025. Exchange leaf certificates rotate every few months, so a pin compiled into the binary either blocks all connections once it goes stale or has to fail open.

Pins are read from `config/certificate_pins.json`, next to `secure_config.json`:

- File absent: connections rely on chain and hostname verification. This is logged at startup.
- File present and valid: pins are enforced for the hosts listed in it.
- File present but unreadable or malformed (including a single host entry without a valid `pins` list): the market data feed is **not** created. A protection you asked for is never silently dropped.

`config/certificate_pins.json` is excluded from Docker build contexts. Pins are not secret, but they are deployment specific.

## How It Works

1. TCP connect, then the TLS handshake with SNI set to the endpoint host.
2. OpenSSL validates the chain against the system trust store and checks the certificate against the hostname. Failure aborts the connection (`SSL handshake failed: certificate verify failed`).
3. If the host has pins, the SHA-256 hash of the SubjectPublicKeyInfo of every certificate in the verified chain (leaf, intermediates, root) is compared with the configured pins.
   - Any match: connection continues (`Certificate pin verified for <host>`).
   - No match and `enforce: true`: connection refused (`Certificate pin verification failed for <host>`).
   - No match and `enforce: false`: a warning is logged and the connection continues.
4. Only then is the WebSocket handshake performed and any subscription (including the signed JWT) sent.

## Configuration File

```json
{
  "enabled": true,
  "certificate_pins": {
    "advanced-trade-ws.coinbase.com": {
      "enforce": true,
      "pins": [
        "BASE64_SHA256_OF_PRIMARY_KEY=",
        "BASE64_SHA256_OF_BACKUP_KEY="
      ]
    }
  }
}
```

- `enabled`: set to `false` to turn pinning off without deleting the file.
- `enforce`: `false` gives report-only behaviour, useful when rolling out a new pin.
- `pins`: Base64 SHA-256 hashes of public keys. Always list at least two.

### What to Pin

Because any certificate in the chain may satisfy a pin, you can choose:

| Pin target | Rotation | Trade-off |
|------------|----------|-----------|
| Leaf key | Every few months | Tightest, but breaks at every renewal unless the key is reused |
| Intermediate CA key | Years | Recommended: survives leaf renewals, still narrows trust to one issuer |
| Root CA key | Many years | Most stable, widest |

Pin an intermediate plus a backup (another intermediate or the root of the same CA) so that an issuer change does not lock you out.

## Extracting Pins

```bash
./scripts/extract_cert_pin.sh
```

prints the leaf pin for the Coinbase endpoints. To get the pin of each certificate the server sends (leaf first, then intermediates):

```bash
HOST=advanced-trade-ws.coinbase.com
openssl s_client -connect "$HOST:443" -servername "$HOST" -showcerts </dev/null 2>/dev/null \
  | awk '/BEGIN CERT/{n++} n{print > ("cert" n ".pem")}'

for f in cert*.pem; do
  openssl x509 -in "$f" -noout -subject
  openssl x509 -in "$f" -pubkey -noout \
    | openssl pkey -pubin -outform DER \
    | openssl dgst -sha256 -binary | openssl base64
done
```

Extract pins over a network you trust, and compare against a second source where possible.

## Updating Pins

1. Extract the new pin and add it to `pins` **alongside** the old one.
2. Restart; check the log for `Certificate pin verified for <host>`.
3. Remove the old pin once the new certificate is in service.

No rebuild is needed.

## Testing

```bash
cd build && cmake --build . --target certificate_pinner_tests
./certificate_pinner_tests
```

The suite generates its own certificates, so it does not depend on the network or on any exchange's current certificate. One additional test fetches a real certificate and is skipped when the endpoint cannot be reached.

## Troubleshooting

### `SSL handshake failed: certificate verify failed`

The chain or hostname check failed. Causes: a TLS-intercepting proxy, a missing or outdated system CA bundle, a wrong system clock, or an endpoint override whose certificate does not cover that host. Pinning is not involved.

### `Certificate pin verification failed for <host>`

Chain and hostname were valid, but nothing in the chain matches your pins: either the exchange changed issuer or key, or something is presenting a different (CA-valid) certificate. Extract the current pins from a trusted network and compare before changing anything.

### `Failed to load certificate pins from ...; refusing to create the market data feed`

`config/certificate_pins.json` exists but is not valid. Fix the file, or remove it to run without pinning.

### `Certificate pin mismatch for <host> (not enforced)`

The host is in report-only mode (`enforce: false`).

## API Reference

```cpp
utils::CertificatePinner pinner;                 // no pins
pinner.addPin(hostname, base64Sha256Pin, /*enforce=*/true);
pinner.loadPinsFromFile("config/certificate_pins.json");

pinner.hasPins(hostname);
pinner.verifyCertificate(hostname, x509);        // single certificate
pinner.verifyChain(hostname, chain);             // std::vector<X509*>
pinner.verifyFingerprints(hostname, fingerprints);

CertificatePinner::getCertificateFingerprint(x509);
pinner.setEnabled(false);
```

`WebSocketMarketDataFeed::loadCertificatePins(path)` installs pins on a feed before `start()`; `ExchangeConnectorFactory` calls it automatically when the pin file exists.

## References

- **Implementation:** `core/utils/CertificatePinner.{h,cpp}`
- **Connection code:** `exchange/connector/WebSocketMarketDataFeed.cpp` (`connectWebSocket`, `verifyPinnedCertificates`)
- **Tests:** `tests/unit/CertificatePinnerTest.cpp`
- **Extraction script:** `scripts/extract_cert_pin.sh`
- See the [Credentials Guide](./credentials.md) for API key storage
