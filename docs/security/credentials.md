# Security & API Key Management

This document describes PinnacleMM's approach to security, focusing on how exchange API credentials are handled, stored, and protected.

## Overview

PinnacleMM requires API keys to connect to cryptocurrency exchanges for live trading. These credentials are highly sensitive and require proper security measures. Our system uses industry-standard encryption practices to protect this data both in storage and during use.

## Credential Management Architecture

The credential management system consists of several key components:

1. **ApiCredentials Class**: Manages encrypted API keys, secrets, and passphrases
2. **SecureConfig**: Handles loading and saving encrypted configuration data
3. **Master Password**: Single key used to encrypt/decrypt all credentials
4. **Encryption Engine**: AES-256-GCM authenticated encryption with a PBKDF2-derived key

### Security Principles

PinnacleMM follows these security principles for API key management:

- **Never store plaintext credentials**: All sensitive data is encrypted
- **Minimize exposure**: Credentials are decrypted only when needed
- **Defense in depth**: Multiple layers of protection
- **Secure defaults**: Conservative security settings by default

## Encryption Details

- **Algorithm**: AES-256-GCM (authenticated encryption). A wrong password or any modification of the file is detected and the file is rejected; nothing is decrypted from a file that fails the check.
- **Key Derivation**: PBKDF2-HMAC-SHA256, 600,000 iterations. The count is stored in the file so it can be raised later.
- **Salt**: Unique 32-byte random salt per save
- **Nonce**: Random 12-byte nonce per save
- **Header binding**: The format version, iteration count and salt are authenticated together with the ciphertext, so they cannot be altered or downgraded.
- **File handling**: Written to a temporary file with mode `0600`, flushed to disk, then renamed over the store, so a crash cannot leave a half-written file. A store found with group/other permissions is tightened to `0600` when opened.
- **Secure Input**: Password masking with platform-specific terminal control
- **Memory Security**: Derived keys, decrypted buffers, stored values and the entered passwords are overwritten (`OPENSSL_cleanse`) when no longer needed. The master password is not retained after the store has been opened. This reduces exposure; it cannot guarantee that no copy remains (for example in swapped-out pages).

The encryption implementation uses OpenSSL's EVP interface (`exchange/connector/SecureConfig.cpp`).

### Master Password

`--setup-credentials` requires a master password of at least 8 characters containing upper case, lower case, a digit and a special character. The password is the only protection for the stored keys if the file is ever copied, so longer is better.

## Credential Storage Format

```json
{
  "version": 2,
  "cipher": "AES-256-GCM",
  "kdf": "PBKDF2-HMAC-SHA256",
  "iterations": 600000,
  "salt": "base64-encoded-32-byte-salt",
  "data": "base64(nonce || ciphertext || tag)",
  "timestamp": "ISO-8601-timestamp"
}
```

- **data**: 12-byte nonce, the encrypted credentials, and the 16-byte authentication tag
- **salt**: random salt unique per save
- **timestamp**: informational only (not authenticated)

### Files From Older Versions

Stores written before the authenticated format (no `version` field: AES-256-CBC, 100,000 PBKDF2 iterations) are still readable. The first time such a store is opened in live mode with the correct password it is rewritten in the current format, and this is logged. Older builds cannot read the upgraded file. Until a legacy file has been upgraded it has no integrity protection, so upgrade stores promptly and do not keep old copies around.

## API Credential Setup

### Initial Setup

When setting up API credentials for the first time:

1. Run PinnacleMM with the `--setup-credentials` flag
2. Create a master password when prompted, and repeat it (a script that pipes the password in sends it once)
3. Enter your exchange API credentials
4. Credentials are encrypted and saved to the configuration directory

### Example:

```bash
$ ./pinnaclemm --setup-credentials

=== PinnacleMM API Credential Setup ===

Create a master password (used to encrypt all API credentials):
Repeat the master password:

--- coinbase Configuration ---
Configure coinbase credentials? (y/n): y
Enter API Key: ...
Enter API Secret:
Enter Passphrase (required for coinbase):
✓ coinbase credentials configured successfully
...
✓ Configuration saved to .../config/secure_config.json
```

Secrets are not echoed. API keys containing whitespace or control characters are rejected rather than stored.

### Changing Stored Credentials

Run `--setup-credentials` again to add an exchange or to replace its credentials. Setup asks for the master password of the existing store and keeps the credentials of every exchange you skip. With a wrong password it stops and leaves the file as it is.

To start over with a new master password, move `config/secure_config.json` away first and enter all credentials again.

### Using Stored Credentials

When running PinnacleMM in live mode, you'll be prompted for your master password. Live mode never creates a store: if there is none, it stops and asks you to run `--setup-credentials` first.

```bash
$ ./pinnaclemm --mode live --exchange coinbase --symbol BTC-USD

Enter master password: **********
[2025-04-05 20:17:57.483] [pinnaclemm] [info] Connected to live exchange: coinbase
```

## Implementation Details

### ApiCredentials Class

The `ApiCredentials` class provides a secure interface for accessing exchange credentials:

```cpp
class ApiCredentials {
public:
    // Create empty credentials
    ApiCredentials();

    // Load credentials from encrypted file
    bool loadFromFile(const std::string& filename, const std::string& masterPassword);

    // Save credentials to encrypted file
    bool saveToFile(const std::string& filename, const std::string& masterPassword) const;

    // Add or update credentials for an exchange
    void setCredentials(
        const std::string& exchange,
        const std::string& apiKey,
        const std::string& apiSecret,
        const std::string& passphrase = ""
    );

    // Check if credentials exist for an exchange
    bool hasCredentials(const std::string& exchange) const;

    // Get API key for an exchange
    std::optional<std::string> getApiKey(const std::string& exchange) const;

    // Get API secret for an exchange
    std::optional<std::string> getApiSecret(const std::string& exchange) const;

    // Get API passphrase for an exchange
    std::optional<std::string> getPassphrase(const std::string& exchange) const;
};
```

## Best Practices for Users

As a user of PinnacleMM, follow these guidelines to keep your API credentials secure:

1. **Use a strong master password**: Choose a complex password with a mix of characters
2. **Limit API key permissions**: Only grant trading permissions needed for market making
3. **Use IP restrictions**: Set up IP restrictions on exchange API keys when possible
4. **Separate test and production keys**: Use different API keys for testing and production
5. **Regular rotation**: Change API keys periodically
6. **Secure your system**: Keep the system running PinnacleMM secure with updates

## Security Considerations for Development

If you're contributing to PinnacleMM, follow these guidelines:

1. **Never commit credentials**: Don't include API keys in source code or commits
2. **Avoid debug logging**: Don't log sensitive information, even in debug mode
3. **Memory handling**: Clear sensitive data from memory after use
4. **Error messages**: Don't expose sensitive information in error messages
5. **Input validation**: Validate all user input before processing

## Live Trading with Real Market Data

**Current Implementation Status**: Production-ready for Coinbase

PinnacleMM now supports live market data from Coinbase Pro WebSocket feeds:

- **Real-time ticker updates**: Live BTC-USD prices (~$109,200+)
- **WebSocket connectivity**: Secure SSL/TLS connection using Boost.Beast
- **Data processing**: Multiple market updates per second with volume data
- **Verified TLS**: The exchange certificate is validated against the system trust store and the endpoint hostname; optional public-key pinning (see [Certificate Pinning](./CERTIFICATE_PINNING.md))

### Getting Coinbase Pro API Credentials

1. **Create Coinbase Account**: Sign up at [coinbase.com](https://coinbase.com) or [pro.coinbase.com](https://pro.coinbase.com)
2. **Generate API Key**: Go to Settings → API → Create API Key
3. **Set Permissions**: Enable "View" permissions (no trading permissions needed for market data)
4. **Note Important**: Coinbase Pro is now Coinbase Advanced Trade, but the WebSocket feeds still work
5. **Save Credentials**: Record your API Key, Secret, and Passphrase securely

**Note**: For ticker data (current implementation), API credentials are optional as the ticker channel is public. However, credentials are required for order book data (level2/level3 channels) and order execution.

### Quick Start with Live Data

1. **Setup** (one-time):
   ```bash
   ./pinnaclemm --setup-credentials
   ```

2. **Run live**:
   ```bash
   ./pinnaclemm --mode live --exchange coinbase --symbol BTC-USD --verbose
   ```

3. **Monitor**: Watch real-time price feeds and trading activity

### Security Notes for Live Trading

- **Credential Encryption**: API keys encrypted with AES-256-GCM, key derived with PBKDF2 (600,000 iterations, unique salt); store file is owner-only (`0600`)
- **Master Password**: Required for each live session, never stored, masked on input, wiped from memory once the store is open
- **TLS**: Certificate chain and hostname are always verified; TLS 1.2+ only; plain `ws://` endpoints are refused
- **Certificate Pinning**: Optional, configured in `config/certificate_pins.json`; no pins are built in
- **Logging**: Subscription messages (which carry the signed JWT) are never logged; received payloads are logged truncated at debug level only
- **Input Validation**: Command line values (symbols, exchange, paths, ports) and credential setup input are validated before use
- **Rate Limiting**: The visualization REST API and WebSocket endpoint are rate limited per client address
- **Audit Logging**: Security events are logged to `logs/audit.log`
- **Minimal Permissions**: Only "View" permissions needed for market data
- **No Trading**: Current implementation is market data only (no order execution)

### Visualization Dashboard Exposure

The dashboard servers (`--enable-visualization`) expose positions, P&L and risk state and have no user accounts:

- They listen on `127.0.0.1` by default. `--viz-bind 0.0.0.0` exposes them to the network.
- Set the `PINNACLE_VIZ_TOKEN` environment variable to require a token for the API and the WebSocket . The REST API takes it in the `Authorization: Bearer <token>` header only; the WebSocket also accepts `?token=<token>`, because browsers cannot set headers there. Open the dashboard as `http://host:8081/?token=<token>`. Health and readiness probes and the static dashboard files stay open. A warning is logged when listening on a non-loopback address without a token.
- Five wrong tokens from one client address within 15 minutes lock that address out for 5 minutes (HTTP 429), including for the correct token; after that the address gets a fresh five attempts. A request with no token at all is refused but not counted. Requests a browser makes on behalf of another website are refused (403) before the token is examined, and because the REST API ignores tokens in the URL, a web page cannot use up your attempts by embedding API links. Clients that share one address (for example behind a reverse proxy) share the lockout.
- Browser access is limited to the dashboard itself: the WebSocket only accepts the `Origin` `http://<host>:<viz-api-port>`, and both servers check the `Host` header. Other websites, DNS rebinding pages and pages served from other local ports cannot read the data through your browser. Use `--viz-allowed-origins` to allow a reverse-proxy hostname, or `null` for a dashboard opened from `file://`.
- In a container the loopback default is not reachable through published ports or Kubernetes probes; pass `--viz-bind 0.0.0.0` there and set `PINNACLE_VIZ_TOKEN`.
- Traffic is plain HTTP/WS. Put a TLS-terminating reverse proxy in front before exposing it beyond a trusted network; the token is otherwise sent in the clear.

## Security Enhancements

Implemented:

1. **Authenticated credential encryption** with atomic, owner-only storage
2. **Secure Input**: Password masking and memory clearing
3. **TLS hostname verification** and optional public-key pinning for exchange connections
4. **Input Validation** of command line and setup input
5. **Audit Logging** of security events
6. **Rate Limiting** and access controls on the visualization servers

Planned future improvements:

1. **Hardware security module (HSM) support**: Store keys in dedicated hardware
2. **Two-factor authentication**: Add 2FA for accessing credentials
3. **Key rotation automation**: Automate the process of rotating API keys
4. **Secure enclave support**: Use secure enclaves on supporting hardware
