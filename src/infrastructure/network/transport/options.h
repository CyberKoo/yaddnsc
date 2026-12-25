//
// net — construction-time options for transport streams and QUIC connections.
//
// Deliberately small:
//   - no connect/read/write timeouts: a deadline is the caller's cancel scope
//     (`with_timeout(...)`), never an I/O parameter;
//   - no bootstrap_dns: HTTP receives an injected hostname resolver;
//   - no address_family: the connection target is an already-resolved
//     InetAddress, so the family is carried by the value itself.
// Nothing is silently accepted and ignored.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_OPTIONS_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_OPTIONS_H

#include <optional>
#include <string>
#include <vector>

namespace net {

/// Connection-level options shared by TcpStream, TlsStream, and QUIC connections.
struct ConnectOptions {
    /// Outbound interface name (SO_BINDTODEVICE). Linux only; on platforms
    /// without it the binding is best-effort and skipped.
    std::optional<std::string> interface{};
};

/// Per-stream/per-connection TLS options shared by TlsStream and QUIC connections.
///
/// Trust policy lives in TlsTrustOptions instead: it is consumed once by
/// TlsContext::create() and shared through the built context, so a field set
/// here can never be silently ignored.
struct TlsOptions {
    /// Hostname used for SNI and certificate verification. Layers that know the
    /// origin name (the HTTP clients, the DoT/DoQ resolvers) default this to the
    /// target host when it is a name — never an IP literal, which RFC 6066 §3
    /// forbids in SNI; an explicitly empty string suppresses that default.
    /// With no name, the connection target itself is the identity: verification
    /// against the IP literal and no SNI.
    std::optional<std::string> sni_hostname{};

    /// Owned ALPN protocol list in wire format, e.g. {2, 'h', '2'}.
    std::vector<unsigned char> alpn_proto{};
};

/// Trust policy, consumed exactly once by TlsContext::create().
struct TlsTrustOptions {
    /// Verify the peer certificate (fail-closed). Default: true.
    bool verify_peer{true};

    /// Explicit CA bundle path. Default: Utils::Cert::discover_ca_bundle().
    /// Without a discovered bundle, eagerly snapshot SSL_CERT_DIR when set or
    /// the default OpenSSL hashed cert directory otherwise. Missing/empty or
    /// malformed indexed sources fail closed; no lazy lookup is installed.
    std::optional<std::string> ca_bundle{};

    /// Explicit hashed CA directory to snapshot eagerly (takes precedence over
    /// discovery when ca_bundle is unset; fail-closed on empty/invalid dir).
    std::optional<std::string> ca_dir{};
};

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_OPTIONS_H
