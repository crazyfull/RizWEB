// Name resolution of the HTTP client: ordinary DNS first, DNS over HTTPS as the failover, ignored address ranges.
#include "Client/clsHTTPFetcher.h"
#include "Client/clsHTTPResolver.h"
#include "clsWEBMaster.h"
#include "testFramework.h"
#include <atomic>
#include <mutex>

using namespace rizweb;

namespace {

constexpr uint16_t kDohPort = 18761;
constexpr uint16_t kTargetPort = 18762;

struct DnsServers
{
    WEBMaster doh;
    WEBMaster target;
    std::atomic<int> dohHits { 0 };
    std::mutex mutex;
    std::string lastName, lastType, lastAccept;
    std::string answerAddress = "127.0.0.1";
    bool started = false;

    DnsServers()
    {
        doh.settings().httpPort = kDohPort;
        doh.settings().sslPort = 0;
        doh.get("/resolve", [this](HTTPClient &, HTTPRequest &req, HTTPResponse &res) {
            ++dohHits;
            std::string address;
            {
                std::lock_guard<std::mutex> lock(mutex);
                const std::string *name = req.queryField("name");
                const std::string *type = req.queryField("type");
                lastName = name ? *name : "";
                lastType = type ? *type : "";
                const std::string *accept = req.headerField("accept");
                lastAccept = accept ? *accept : "";
                address = answerAddress;
            }
            res.setContentType("application/json");
            if (address == "NXDOMAIN")
                res.write("{\"Status\":3}");
            else if (lastType == "A")
                res.write("{\"Status\":0,\"Answer\":[{\"name\":\"x.\",\"type\":5,\"TTL\":60,\"data\":\"alias.example.\"},{\"name\":\"alias.example.\",\"type\":1,\"TTL\":60,\"data\":\"" + address + "\"}]}");
            else
                res.write("{\"Status\":0}");
            res.flush(200);
        });
        target.settings().httpPort = kTargetPort;
        target.settings().sslPort = 0;
        target.get("/who", [](HTTPClient &, HTTPRequest &req, HTTPResponse &res) {
            const std::string *host = req.headerField("host");
            res.write(host ? *host : "");
            res.flush(200);
        });
        started = doh.start() && target.start();
    }
    ~DnsServers()
    {
        doh.stop();
        target.stop();
    }
};

DnsServers &servers()
{
    static DnsServers instance;
    return instance;
}

struct Fetcher
{
    HTTPFetcher fetcher;
    std::atomic<int> systemCalls { 0 };

    Fetcher(DnsMode mode, std::function<bool(const std::string &, std::vector<std::string> &, std::string &)> system)
    {
        servers();
        HTTPDnsSettings dns;
        dns.mode = mode;
        dns.dohServers = { DohServer { "http://127.0.0.1:" + std::to_string(kDohPort) + "/resolve", {} } };
        dns.systemResolver = [this, system](const std::string &host, std::vector<std::string> &addresses, std::string &error) {
            ++systemCalls;
            return system(host, addresses, error);
        };
        fetcher.setDnsSettings(dns);
    }

    HTTPFetchResponse get(const std::string &host)
    {
        return fetcher.get("http://" + host + ":" + std::to_string(kTargetPort) + "/who");
    }
};

} // namespace

TEST(ipRangeMatching)
{
    IpRange range;
    CHECK(IpRange::parse("10.0.0.0/8", range));
    CHECK(range.contains("10.1.2.3") && range.contains("10.255.255.255"));
    CHECK(!range.contains("11.0.0.1") && !range.contains("9.255.255.255") && !range.contains("not an ip"));
    CHECK(!range.contains("::1"));
    CHECK(IpRange::parse("192.168.16.0/20", range));
    CHECK(range.contains("192.168.31.9") && !range.contains("192.168.32.1"));
    CHECK(IpRange::parse("fd00::/8", range));
    CHECK(range.contains("fd12:3456::1") && !range.contains("fe80::1"));
    CHECK(IpRange::parse("8.8.8.8", range));
    CHECK(range.contains("8.8.8.8") && !range.contains("8.8.4.4"));
    CHECK(!IpRange::parse("10.0.0.0/33", range) && !IpRange::parse("10.0.0.0/x", range) && !IpRange::parse("example.com", range));
}

TEST(dohAnswerParsing)
{
    std::vector<std::string> out;
    std::string error;
    const char *google = "{\"Status\":0,\"TC\":false,\"Question\":[{\"name\":\"a.com.\",\"type\":1}],\"Answer\":[{\"name\":\"a.com.\",\"type\":5,\"TTL\":1,\"data\":\"b.com.\"},"
                         "{\"name\":\"b.com.\",\"type\":1,\"TTL\":300,\"data\":\"93.184.216.34\"},{\"name\":\"b.com.\",\"type\":1,\"TTL\":300,\"data\":\"junk\"}]}";
    CHECK(HTTPResolver::parseDohAnswer(google, 1, out, error));
    CHECK_EQ(out.size(), size_t(1));
    CHECK_EQ(out[0], std::string("93.184.216.34"));
    out.clear();
    CHECK(HTTPResolver::parseDohAnswer("{\"Status\":0,\"Answer\":[{\"type\":28,\"data\":\"2606:2800:220:1::1\"}]}", 28, out, error) && out.size() == 1);
    out.clear();
    CHECK(HTTPResolver::parseDohAnswer("{\"Status\":0}", 1, out, error) && out.empty());
    CHECK(!HTTPResolver::parseDohAnswer("{\"Status\":3}", 1, out, error));
    CHECK(error.find("NXDOMAIN") != std::string::npos);
    CHECK(!HTTPResolver::parseDohAnswer("<html>", 1, out, error));
    CHECK(!HTTPResolver::parseDohAnswer("{\"Answer\":[]}", 1, out, error));
}

TEST(dohIsTheFailoverForAPoisonedAnswer)
{
    DnsServers &s = servers();
    CHECK(s.started);
    Fetcher f(DnsMode::DoHFailover, [](const std::string &, std::vector<std::string> &out, std::string &) { out = { "10.10.34.35" }; return true; });
    int before = s.dohHits;
    HTTPFetchResponse r = f.get("poisoned.test");
    CHECK(r.ok());
    CHECK_EQ(r.body, "poisoned.test:" + std::to_string(kTargetPort));      // Host header keeps the URL host
    CHECK(s.dohHits > before);
    std::lock_guard<std::mutex> lock(s.mutex);
    CHECK_EQ(s.lastName, std::string("poisoned.test"));
    CHECK_EQ(s.lastAccept, std::string("application/dns-json"));
}

TEST(dohIsNotUsedWhenOrdinaryDnsWorks)
{
    DnsServers &s = servers();
    Fetcher f(DnsMode::DoHFailover, [](const std::string &, std::vector<std::string> &out, std::string &) { out = { "127.0.0.1" }; return true; });
    int before = s.dohHits;
    CHECK(f.get("fine.test").ok());
    CHECK_EQ(s.dohHits.load(), before);
    CHECK_EQ(f.systemCalls.load(), 1);
}

TEST(dohIsTheFailoverWhenOrdinaryDnsFails)
{
    DnsServers &s = servers();
    Fetcher f(DnsMode::DoHFailover, [](const std::string &, std::vector<std::string> &, std::string &error) { error = "SERVFAIL"; return false; });
    int before = s.dohHits;
    CHECK(f.get("broken.test").ok());
    CHECK(s.dohHits > before);
}

TEST(anIgnoredAddressMakesTheWholeDnsAnswerSuspect)
{
    // Real case: a poisoned resolver answers with 10.10.34.36 AND a made-up IPv6 address next to it. The IPv6 one is
    // outside 10.0.0.0/8 but just as fake, so one ignored address means "do not trust this answer": ask DoH.
    DnsServers &s = servers();
    Fetcher f(DnsMode::DoHFailover, [](const std::string &, std::vector<std::string> &out, std::string &) {
        out = { "10.10.34.36", "2001:4188:2:600:10:10:34:36" };
        return true;
    });
    int before = s.dohHits;
    HTTPFetchResponse r = f.get("www.youtube.test");
    CHECK(r.ok());
    CHECK(s.dohHits > before);
}

TEST(aCleanDnsAnswerWithSeveralAddressesIsUsedAsIs)
{
    DnsServers &s = servers();
    Fetcher f(DnsMode::DoHFailover, [](const std::string &, std::vector<std::string> &out, std::string &) { out = { "::1", "127.0.0.1" }; return true; });
    int before = s.dohHits;
    CHECK(f.get("clean.test").ok());
    CHECK_EQ(s.dohHits.load(), before);
}

TEST(dohOnlyNeverAsksOrdinaryDns)
{
    Fetcher f(DnsMode::DoHOnly, [](const std::string &, std::vector<std::string> &out, std::string &) { out = { "127.0.0.1" }; return true; });
    CHECK(f.get("onlydoh.test").ok());
    CHECK_EQ(f.systemCalls.load(), 0);
}

TEST(systemOnlyDoesNotUseDohAndReportsTheIgnoredAddress)
{
    DnsServers &s = servers();
    Fetcher f(DnsMode::SystemOnly, [](const std::string &, std::vector<std::string> &out, std::string &) { out = { "10.10.34.35" }; return true; });
    int before = s.dohHits;
    HTTPFetchResponse r = f.get("sysonly.test");
    CHECK(!r.completed());
    CHECK(r.error.find("ignored address") != std::string::npos);
    CHECK_EQ(s.dohHits.load(), before);
}

TEST(dohAnswerInsideAnIgnoredRangeFails)
{
    DnsServers &s = servers();
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.answerAddress = "10.9.9.9";
    }
    Fetcher f(DnsMode::DoHOnly, [](const std::string &, std::vector<std::string> &, std::string &) { return false; });
    HTTPFetchResponse r = f.get("allpoisoned.test");
    CHECK(!r.completed());
    CHECK(r.error.find("cannot resolve") != std::string::npos);
    std::lock_guard<std::mutex> lock(s.mutex);
    s.answerAddress = "127.0.0.1";
}

TEST(nxdomainFromDohIsReported)
{
    DnsServers &s = servers();
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.answerAddress = "NXDOMAIN";
    }
    Fetcher f(DnsMode::DoHOnly, [](const std::string &, std::vector<std::string> &, std::string &) { return false; });
    HTTPFetchResponse r = f.get("nothere.test");
    CHECK(!r.completed());
    CHECK(r.error.find("NXDOMAIN") != std::string::npos);
    std::lock_guard<std::mutex> lock(s.mutex);
    s.answerAddress = "127.0.0.1";
}

TEST(answersAreCachedAndTheNextAddressIsTriedOnConnectFailure)
{
    DnsServers &s = servers();
    // ::1 has no listener (the test server is IPv4 only): the second address must be used
    Fetcher f(DnsMode::DoHFailover, [](const std::string &, std::vector<std::string> &out, std::string &) { out = { "10.1.1.1" }; return true; });
    HTTPDnsSettings dns = f.fetcher.dnsSettings();
    dns.systemResolver = [](const std::string &, std::vector<std::string> &out, std::string &) { out = { "::1", "127.0.0.1" }; return true; };
    f.fetcher.setDnsSettings(dns);
    CHECK(f.get("twoaddr.test").ok());
    int before = s.dohHits;
    CHECK(f.get("twoaddr.test").ok());                 // second request: cached answer
    CHECK_EQ(s.dohHits.load(), before);
}

TEST(pinnedConnectAddressSkipsResolution)
{
    servers();
    Fetcher f(DnsMode::DoHFailover, [](const std::string &, std::vector<std::string> &, std::string &) { return false; });
    HTTPFetchRequest request;
    request.url = "http://pinned.test:" + std::to_string(kTargetPort) + "/who";
    request.connectAddress = "127.0.0.1";
    HTTPFetchResponse r = f.fetcher.fetch(request);
    CHECK(r.ok());
    CHECK_EQ(f.systemCalls.load(), 0);
}
