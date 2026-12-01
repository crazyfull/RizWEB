#ifndef CLSHTTPDNSSETTINGS_H
#define CLSHTTPDNSSETTINGS_H
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace rizweb {

enum class DnsMode
{
    SystemOnly,     // ordinary DNS only
    DoHFailover,    // ordinary DNS first; DoH when it fails or answers only with an ignored address (default)
    DoHOnly         // DNS over HTTPS only
};

// A DNS-over-HTTPS server using the JSON API (like https://dns.google/resolve?name=example.com&type=A).
struct DohServer
{
    std::string url;                                  // https://dns.google/resolve   (http:// works too: tests / trusted networks only)
    std::vector<std::string> bootstrapAddresses;      // IPs to connect to, so that finding the DoH server needs no DNS.
                                                      // The certificate is still checked against the host name in |url|.
                                                      // Empty: the host name of |url| is resolved with ordinary DNS.
};

// How HTTPFetcher turns a host name into an address. Everything here can be changed (HTTPFetcher::setDnsSettings).
struct HTTPDnsSettings
{
    DnsMode mode = DnsMode::DoHFailover;

    // Tried in order. Default: Google Public DNS.
    std::vector<DohServer> dohServers = { DohServer { "https://dns.google/resolve", { "8.8.8.8", "8.8.4.4" } } };

    // Addresses inside these ranges (CIDR) are thrown away from every answer. A network that poisons DNS often
    // answers with a private address (for example 10.10.34.x); such an answer is then not used and DoH is asked.
    std::vector<std::string> ignoredRanges = { "10.0.0.0/8" };

    uint32_t dohTimeoutSeconds = 5;                   // per DoH request
    uint32_t cacheSeconds = 60;                       // 0 = no cache (the DNS TTL is not used)

    // Replaces the ordinary resolver (default: getaddrinfo, run on a helper thread). Return false with |error| on
    // failure. Useful for tests and for programs that have their own DNS.
    std::function<bool(const std::string &host, std::vector<std::string> &addresses, std::string &error)> systemResolver;
};

} // namespace rizweb

#endif // CLSHTTPDNSSETTINGS_H
