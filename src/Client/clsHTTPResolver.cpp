#include "clsHTTPResolver.h"
#include "../Utils/clsRizLog.h"
#include "../clsNetBackend.h"
#include "clsHTTPUrl.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <future>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#endif

namespace rizweb {

// ---------------------------------------------------------------------------------------------
// IpRange
// ---------------------------------------------------------------------------------------------

namespace {

bool parseAddress(const std::string &text, int &family, uint8_t *bytes)
{
    if (inet_pton(AF_INET, text.c_str(), bytes) == 1) {
        family = AF_INET;
        return true;
    }
    if (inet_pton(AF_INET6, text.c_str(), bytes) == 1) {
        family = AF_INET6;
        return true;
    }
    return false;
}

} // namespace

bool IpRange::parse(const std::string &text, IpRange &range)
{
    std::string address = text;
    int prefix = -1;
    size_t slash = text.find('/');
    if (slash != std::string::npos) {
        address = text.substr(0, slash);
        std::string number = text.substr(slash + 1);
        if (number.empty() || number.size() > 3 || number.find_first_not_of("0123456789") != std::string::npos)
            return false;
        prefix = std::atoi(number.c_str());
    }
    IpRange result;
    if (!parseAddress(address, result.family, result.bytes))
        return false;
    int maximum = result.family == AF_INET ? 32 : 128;
    if (prefix < 0)
        prefix = maximum;
    if (prefix > maximum)
        return false;
    result.prefix = prefix;
    range = result;
    return true;
}

bool IpRange::contains(const std::string &address) const
{
    int family = 0;
    uint8_t bytes[16] = {};
    if (!parseAddress(address, family, bytes) || family != this->family)
        return false;
    int fullBytes = prefix / 8;
    if (fullBytes > 0 && std::memcmp(bytes, this->bytes, static_cast<size_t>(fullBytes)) != 0)
        return false;
    int rest = prefix % 8;
    if (rest == 0)
        return true;
    uint8_t mask = static_cast<uint8_t>(0xFF << (8 - rest));
    return (bytes[fullBytes] & mask) == (this->bytes[fullBytes] & mask);
}

// ---------------------------------------------------------------------------------------------
// DoH answer parsing (a small JSON reader, only what the answer needs)
// ---------------------------------------------------------------------------------------------

namespace {

struct JsonValue
{
    enum Kind { Null, Bool, Number, String, Array, Object } kind = Null;
    double number = 0;
    std::string text;
    std::vector<JsonValue> items;
    std::vector<std::pair<std::string, JsonValue>> members;

    const JsonValue *find(const char *name) const
    {
        for (const auto &member : members)
            if (member.first == name)
                return &member.second;
        return nullptr;
    }
};

class JsonReader
{
public:
    explicit JsonReader(std::string_view text) : m_text(text) {}

    bool parse(JsonValue &out)
    {
        skip();
        if (!value(out, 0))
            return false;
        skip();
        return m_position == m_text.size();
    }

private:
    void skip()
    {
        while (m_position < m_text.size() && (m_text[m_position] == ' ' || m_text[m_position] == '\t' || m_text[m_position] == '\r' || m_text[m_position] == '\n'))
            ++m_position;
    }

    bool literal(const char *word)
    {
        size_t length = std::strlen(word);
        if (m_text.compare(m_position, length, word) != 0)
            return false;
        m_position += length;
        return true;
    }

    bool string(std::string &out)
    {
        if (m_position >= m_text.size() || m_text[m_position] != '"')
            return false;
        ++m_position;
        out.clear();
        while (m_position < m_text.size()) {
            char c = m_text[m_position++];
            if (c == '"')
                return true;
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (m_position >= m_text.size())
                return false;
            char e = m_text[m_position++];
            switch (e) {
            case '"': case '\\': case '/': out.push_back(e); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u':
                if (m_position + 4 > m_text.size())
                    return false;
                out.push_back('?');                       // never needed for DNS data
                m_position += 4;
                break;
            default: return false;
            }
        }
        return false;
    }

    bool value(JsonValue &out, int depth)
    {
        if (depth > 16 || m_position >= m_text.size())
            return false;
        char c = m_text[m_position];
        if (c == '{') {
            ++m_position;
            out.kind = JsonValue::Object;
            skip();
            if (m_position < m_text.size() && m_text[m_position] == '}') {
                ++m_position;
                return true;
            }
            for (;;) {
                skip();
                std::string key;
                if (!string(key))
                    return false;
                skip();
                if (m_position >= m_text.size() || m_text[m_position++] != ':')
                    return false;
                skip();
                JsonValue member;
                if (!value(member, depth + 1))
                    return false;
                out.members.emplace_back(std::move(key), std::move(member));
                skip();
                if (m_position >= m_text.size())
                    return false;
                char next = m_text[m_position++];
                if (next == '}')
                    return true;
                if (next != ',')
                    return false;
            }
        }
        if (c == '[') {
            ++m_position;
            out.kind = JsonValue::Array;
            skip();
            if (m_position < m_text.size() && m_text[m_position] == ']') {
                ++m_position;
                return true;
            }
            for (;;) {
                skip();
                JsonValue item;
                if (!value(item, depth + 1))
                    return false;
                out.items.push_back(std::move(item));
                skip();
                if (m_position >= m_text.size())
                    return false;
                char next = m_text[m_position++];
                if (next == ']')
                    return true;
                if (next != ',')
                    return false;
            }
        }
        if (c == '"') {
            out.kind = JsonValue::String;
            return string(out.text);
        }
        if (literal("true") || literal("false")) {
            out.kind = JsonValue::Bool;
            return true;
        }
        if (literal("null")) {
            out.kind = JsonValue::Null;
            return true;
        }
        size_t start = m_position;
        while (m_position < m_text.size() && std::strchr("+-0123456789.eE", m_text[m_position]))
            ++m_position;
        if (start == m_position)
            return false;
        out.kind = JsonValue::Number;
        out.number = std::atof(std::string(m_text.substr(start, m_position - start)).c_str());
        return true;
    }

    std::string_view m_text;
    size_t m_position = 0;
};

std::string urlEncode(const std::string &text)
{
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : text) {
        if (std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~')
            out.push_back(static_cast<char>(c));
        else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        }
    }
    return out;
}

// Ordinary DNS. IPv4 addresses first.
bool systemLookup(const std::string &host, std::vector<std::string> &addresses, std::string &error)
{
    addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;  //only ipv4 , AF_INET, AF_UNSPEC
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *list = nullptr;
    int code = getaddrinfo(host.c_str(), nullptr, &hints, &list);
    if (code != 0 || !list) {
        error = std::string("DNS lookup failed: ") + gai_strerror(code);
        return false;
    }
    std::vector<std::string> v4, v6;
    for (addrinfo *entry = list; entry; entry = entry->ai_next) {
        char text[INET6_ADDRSTRLEN] = {};
        if (entry->ai_family == AF_INET)
            inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in *>(entry->ai_addr)->sin_addr, text, sizeof(text));
        else if (entry->ai_family == AF_INET6)
            inet_ntop(AF_INET6, &reinterpret_cast<sockaddr_in6 *>(entry->ai_addr)->sin6_addr, text, sizeof(text));
        else
            continue;
        std::vector<std::string> &target = entry->ai_family == AF_INET ? v4 : v6;
        if (std::find(target.begin(), target.end(), text) == target.end())
            target.push_back(text);
    }
    freeaddrinfo(list);
    addresses = v4;
    addresses.insert(addresses.end(), v6.begin(), v6.end());
    return !addresses.empty();
}

} // namespace

bool HTTPResolver::parseDohAnswer(std::string_view json, int type, std::vector<std::string> &addresses, std::string &error)
{
    if (json.size() > 256 * 1024) {
        error = "DoH answer too large";
        return false;
    }
    JsonValue root;
    if (!JsonReader(json).parse(root) || root.kind != JsonValue::Object) {
        error = "DoH answer is not valid JSON";
        return false;
    }
    const JsonValue *status = root.find("Status");
    if (!status || status->kind != JsonValue::Number) {
        error = "DoH answer has no Status";
        return false;
    }
    if (status->number != 0) {
        error = "DoH status " + std::to_string(static_cast<int>(status->number)) + (status->number == 3 ? " (NXDOMAIN)" : "");
        return false;
    }
    const JsonValue *answer = root.find("Answer");
    if (!answer || answer->kind != JsonValue::Array)
        return true;                                      // NOERROR without records
    for (const JsonValue &record : answer->items) {
        const JsonValue *recordType = record.find("type");
        const JsonValue *data = record.find("data");
        if (!recordType || !data || recordType->kind != JsonValue::Number || data->kind != JsonValue::String)
            continue;
        if (static_cast<int>(recordType->number) != type)
            continue;                                      // CNAME chain etc.
        int family = 0;
        uint8_t bytes[16];
        if (!parseAddress(data->text, family, bytes) || family != (type == 1 ? AF_INET : AF_INET6))
            continue;
        addresses.push_back(data->text);
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Resolver state and threads
// ---------------------------------------------------------------------------------------------

struct HTTPResolver::State
{
    struct Task
    {
        std::string host;
        Done done;
    };
    struct CacheEntry
    {
        std::vector<std::string> addresses;
        std::chrono::steady_clock::time_point expires;
    };

    RawFetch rawFetch;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Task> queue;
    std::vector<std::thread> threads;
    HTTPDnsSettings settings;
    std::unordered_map<std::string, CacheEntry> cache;
    bool stopping = false;
    bool warnedBypass = false;

    // ---- on helper threads ----
    void run();
    Result lookup(const std::string &host);
    bool dohQuery(const HTTPDnsSettings &config, const DohServer &server, const std::string &host, int type, std::vector<std::string> &addresses, std::string &error);
    bool dohRequest(const HTTPDnsSettings &config, const std::string &url, const std::string &connectAddress, std::string &body, std::string &error);
};

namespace {
std::vector<IpRange> parseRanges(const std::vector<std::string> &texts)
{
    std::vector<IpRange> ranges;
    for (const std::string &text : texts) {
        IpRange range;
        if (IpRange::parse(text, range))
            ranges.push_back(range);
        else
            RIZLOG_WARN("DNS: ignoring invalid range \"%s\"", text.c_str());
    }
    return ranges;
}

// Keeps the addresses that are outside every ignored range.
std::vector<std::string> usable(const std::vector<std::string> &addresses, const std::vector<IpRange> &ignored)
{
    std::vector<std::string> kept;
    for (const std::string &address : addresses) {
        bool skip = false;
        for (const IpRange &range : ignored)
            if (range.contains(address)) {
                skip = true;
                break;
            }
        if (!skip)
            kept.push_back(address);
    }
    return kept;
}
} // namespace

bool HTTPResolver::State::dohRequest(const HTTPDnsSettings &config, const std::string &url, const std::string &connectAddress, std::string &body, std::string &error)
{
    HTTPFetchRequest request;
    request.url = url;
    request.header("Accept", "application/dns-json");
    request.timeoutSeconds = config.dohTimeoutSeconds ? config.dohTimeoutSeconds : 5;
    request.maxResponseBytes = 256 * 1024;
    request.followRedirects = false;
    request.verifyTLS = true;
    request.tlsBypass = true;                             // DoH requests always use TLS bypass mode
    request.connectAddress = connectAddress;
#if !defined(RIZWEB_HAS_TLS_BYPASS)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!warnedBypass && url.compare(0, 8, "https://") == 0) {
            warnedBypass = true;
            RIZLOG_WARN("DoH asks for TLS bypass mode but the BoringSSL in use has no record-version support: continuing without it");
        }
    }
#endif
    auto promise = std::make_shared<std::promise<HTTPFetchResponse>>();
    std::future<HTTPFetchResponse> future = promise->get_future();
    rawFetch(std::move(request), [promise](HTTPFetchResponse &response) { promise->set_value(std::move(response)); });
    if (future.wait_for(std::chrono::seconds((config.dohTimeoutSeconds ? config.dohTimeoutSeconds : 5) + 5)) != std::future_status::ready) {
        error = "DoH request did not finish";
        return false;
    }
    HTTPFetchResponse response = future.get();
    if (!response.ok()) {
        error = response.error.empty() ? "DoH server answered " + std::to_string(response.status) : response.error;
        return false;
    }
    body = std::move(response.body);
    return true;
}

bool HTTPResolver::State::dohQuery(const HTTPDnsSettings &config, const DohServer &server, const std::string &host, int type, std::vector<std::string> &addresses, std::string &error)
{
    std::string url = server.url + (server.url.find('?') == std::string::npos ? "?" : "&") + "name=" + urlEncode(host) + "&type=" + (type == 1 ? "A" : "AAAA");
    HTTPUrl parsed;
    if (!HTTPUrl::parse(server.url, parsed, error))
        return false;
    std::vector<IpRange> ignored = parseRanges(config.ignoredRanges);

    // Where to connect: the bootstrap addresses, or the DoH server's own name through ordinary DNS.
    std::vector<std::string> targets = server.bootstrapAddresses;
    if (targets.empty()) {
        int family = 0;
        uint8_t bytes[16];
        if (parseAddress(parsed.host, family, bytes)) {
            targets.push_back(parsed.host);
        } else {
            std::vector<std::string> found;
            std::string lookupError;
            if (config.systemResolver ? config.systemResolver(parsed.host, found, lookupError) : systemLookup(parsed.host, found, lookupError))
                targets = usable(found, ignored);
            if (targets.empty()) {
                error = "cannot find the DoH server " + parsed.host + (lookupError.empty() ? "" : ": " + lookupError);
                return false;
            }
        }
    }

    for (const std::string &target : targets) {
        std::string body, requestError;
        if (!dohRequest(config, url, target, body, requestError)) {
            error = requestError;
            continue;
        }
        std::vector<std::string> found;
        if (!parseDohAnswer(body, type, found, error))
            return false;                                 // the server answered: a failed lookup is final
        addresses = usable(found, ignored);
        return true;
    }
    return false;
}

HTTPResolver::Result HTTPResolver::State::lookup(const std::string &host)
{
    Result result;
    HTTPDnsSettings config;
    {
        std::lock_guard<std::mutex> lock(mutex);
        config = settings;
        auto cached = cache.find(host);
        if (cached != cache.end()) {
            if (cached->second.expires > std::chrono::steady_clock::now()) {
                result.addresses = cached->second.addresses;
                return result;
            }
            cache.erase(cached);
        }
    }
    std::vector<IpRange> ignored = parseRanges(config.ignoredRanges);
    std::string reason;

    if (config.mode != DnsMode::DoHOnly) {
        std::vector<std::string> found;
        std::string error;
        bool ok = config.systemResolver ? config.systemResolver(host, found, error) : systemLookup(host, found, error);
        std::vector<std::string> kept = ok ? usable(found, ignored) : std::vector<std::string>();
        // One ignored address (e.g. 10.x next to a fake IPv6) means the whole
        // answer comes from a filtering resolver: distrust all of it.
        if (ok && !found.empty() && kept.size() == found.size()) {
            result.addresses = kept;
        } else {
            if (ok && kept.size() != found.size()) {
                for (const std::string &address : found)
                    if (usable(std::vector<std::string>(1, address), ignored).empty()) {
                        reason = "DNS answer contained an ignored address (" + address + ")";
                        break;
                    }
            } else
                reason = ok ? "DNS answer was empty" : error;
            if (config.mode == DnsMode::SystemOnly) {
                result.error = reason;
                return result;
            }
        }
    }

    if (result.addresses.empty()) {                        // DoH
        std::string last;
        for (const DohServer &server : config.dohServers) {
            std::vector<std::string> found;
            std::string error;
            bool ok = dohQuery(config, server, host, 1, found, error);

            /* ignore ipv6 ip addresses
            if (ok && found.empty())
                ok = dohQuery(config, server, host, 28, found, error);
            */

            if (ok && !found.empty()) {
                result.addresses = found;
                result.usedDoH = true;
                break;
            }
            last = ok ? "no usable address in the DoH answer" : error;
        }
        if (result.addresses.empty())
            result.error = (reason.empty() ? std::string() : reason + "; ") + "DoH: " + (last.empty() ? "no DoH server configured" : last);
    }

    if (!result.addresses.empty() && config.cacheSeconds > 0) {
        std::lock_guard<std::mutex> lock(mutex);
        if (cache.size() >= 512)
            cache.clear();
        cache[host] = CacheEntry { result.addresses, std::chrono::steady_clock::now() + std::chrono::seconds(config.cacheSeconds) };
    }
    return result;
}

void HTTPResolver::State::run()
{
    for (;;) {
        Task task;
        {
            std::unique_lock<std::mutex> lock(mutex);
            wake.wait(lock, [this]() { return stopping || !queue.empty(); });
            if (stopping)
                return;
            task = std::move(queue.front());
            queue.pop_front();
        }
        task.done(lookup(task.host));
    }
}

// ---------------------------------------------------------------------------------------------

HTTPResolver::HTTPResolver(RawFetch rawFetch) : m_state(std::make_shared<State>())
{
    m_state->rawFetch = std::move(rawFetch);
}

HTTPResolver::~HTTPResolver()
{
    stop();
}

void HTTPResolver::setSettings(HTTPDnsSettings settings)
{
    std::lock_guard<std::mutex> lock(m_state->mutex);
    m_state->settings = std::move(settings);
    m_state->cache.clear();
}

HTTPDnsSettings HTTPResolver::settings() const
{
    std::lock_guard<std::mutex> lock(m_state->mutex);
    return m_state->settings;
}

void HTTPResolver::resolve(const std::string &host, Done done)
{
    std::shared_ptr<State> state = m_state;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->stopping) {
            if (state->threads.empty())
                for (int i = 0; i < 3; ++i)
                    state->threads.emplace_back([state]() { state->run(); });
            state->queue.push_back(State::Task { host, std::move(done) });
            state->wake.notify_one();
            return;
        }
    }
    Result result;
    result.error = "the HTTP client is shutting down";
    done(std::move(result));
}

void HTTPResolver::stop()
{
    std::vector<std::thread> threads;
    std::deque<State::Task> pending;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        if (m_state->stopping)
            return;
        m_state->stopping = true;
        threads.swap(m_state->threads);
        pending.swap(m_state->queue);
    }
    m_state->wake.notify_all();
    for (std::thread &thread : threads) {
        if (thread.get_id() == std::this_thread::get_id())
            thread.detach();                               // stopped from one of our own callbacks; the thread holds the state alive
        else if (thread.joinable())
            thread.join();
    }
    for (State::Task &task : pending) {
        Result result;
        result.error = "the HTTP client is shutting down";
        task.done(std::move(result));
    }
}

} // namespace rizweb
