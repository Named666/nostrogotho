# Acquiring from wss:// relays through an nginx TLS proxy

Nostrogotho has no TLS code. Its acquisition client (`acquire = 1`) only
speaks plain `ws://`. Public relays are almost all `wss://`, so for now an
nginx **outbound** proxy on loopback handles TLS to the upstream. nginx
verifies the upstream certificate and SNI. Nostrogotho connects to it with
plain ws:// on 127.0.0.1. Use one nginx `server` (one local port) per upstream.

This is a stopgap. The roadmap is to vendor a permissive pure-C TLS client
(see "TLS roadmap" in docs/ARCHITECTURE-1.md, section 9).

## nginx (1.19+; `/etc/nginx/conf.d/nostrogotho-acquire.conf`)

```nginx
map $http_upgrade $ng_conn_upgrade { default upgrade; '' close; }

# ws://127.0.0.1:17001  ->  wss://relay.example
server {
    listen 127.0.0.1:17001;               # loopback only: never expose this
    location / {
        proxy_pass https://relay.example;  # the upstream wss:// host (port 443)
        proxy_http_version 1.1;
        proxy_set_header Upgrade $http_upgrade;
        proxy_set_header Connection $ng_conn_upgrade;
        proxy_set_header Host relay.example;

        proxy_ssl_server_name on;          # send SNI
        proxy_ssl_name relay.example;
        proxy_ssl_verify on;               # reject bad/mismatched certificates
        proxy_ssl_verify_depth 3;
        proxy_ssl_trusted_certificate /etc/ssl/certs/ca-certificates.crt;
        proxy_ssl_protocols TLSv1.2 TLSv1.3;

        proxy_read_timeout 600s;           # long-lived subscriptions
        proxy_send_timeout 600s;
        proxy_buffering off;
    }
}

# ws://127.0.0.1:17002  ->  wss://other.example   (repeat per upstream)
```

Notes:
- The `Host` header and `proxy_ssl_name` must match the upstream hostname, or
  virtual-hosted relays and certificate checks fail.
- `proxy_pass https://host` resolves the name once at nginx start. If the
  upstream's IP changes, reload nginx, or use a `resolver` with a variable
  `proxy_pass`.
- Upstreams that need a path (`wss://host/nostr`) use `proxy_pass https://host/nostr;`.

## nostrogotho.conf

```
acquire = 1
acquire_relays = ws://127.0.0.1:17001,ws://127.0.0.1:17002
```

Provenance (`relay_source`, `event_source`) records the URL as configured,
i.e. the loopback ws:// address, not the real upstream. Keep a stable port
per upstream so the provenance and cursors stay meaningful. Changing the
port means a new relay_source row, which starts with fresh cursors.

`wss://` in `acquire_relays` is refused at startup with a pointer to this file.
