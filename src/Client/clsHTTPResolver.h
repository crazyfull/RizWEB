#ifndef CLSHTTPRESOLVER_H
#define CLSHTTPRESOLVER_H
#include "clsHTTPDnsSettings.h"
#include "clsHTTPFetchTypes.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace rizweb {

// One CIDR range, IPv4 or IPv6.
struct IpRange
{
    int family = 0;                 // AF_INET / AF_INET6
    uint8_t bytes[16] = {};
    int prefix = 0;

    static bool parse(const std::string &text, IpRange &range);     // "10.0.0.0/8", "fd00::/8", or a single address
    bool contains(const std::string &address) const;                // false for text that is not an address
};

// Host name -> addresses for HTTPFetcher: ordinary DNS first, DNS over HTTPS as the failover (see HTTPDnsSettings).
// The lookups run on helper threads (never on a reactor thread); the DoH requests themselves are sent through
// |rawFetch|, an asynchronous fetch that must not call back into the resolver.
class HTTPResolver
{
public:
    using Callback = std::function<void(HTTPFetchResponse &)>;
    using RawFetch = std::function<void(HTTPFetchRequest, Callback)>;

    struct Result
    {
        std::vector<std::string> addresses;       // usable addresses, empty on failure
        std::string error;
        bool usedDoH = false;
    };
    using Done = std::function<void(Result &&)>;

    explicit HTTPResolver(RawFetch rawFetch);
    ~HTTPResolver();
    HTTPResolver(const HTTPResolver &) = delete;
    HTTPResolver &operator=(const HTTPResolver &) = delete;

    void setSettings(HTTPDnsSettings settings);
    HTTPDnsSettings settings() const;

    // |done| runs on a helper thread. When the resolver is stopped before the lookup ran, it runs with an error.
    void resolve(const std::string &host, Done done);
    void stop();                                      // idempotent; waits for running lookups

    // Exposed for tests. |json| is the body of a DoH JSON answer; collects the data of records of |type| (1 = A, 28 = AAAA).
    static bool parseDohAnswer(std::string_view json, int type, std::vector<std::string> &addresses, std::string &error);

private:
    struct State;
    std::shared_ptr<State> m_state;
};

} // namespace rizweb

#endif // CLSHTTPRESOLVER_H
