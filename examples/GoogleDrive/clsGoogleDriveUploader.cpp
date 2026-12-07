#include "clsGoogleDriveUploader.h"
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

namespace rizweb {
namespace {

const char *kTokenUrl = "https://oauth2.googleapis.com/token";
const char *kUploadUrl = "https://www.googleapis.com/upload/drive/v3/files?uploadType=resumable&supportsAllDrives=true&fields=id";
const size_t kChunk = 8u * 1024 * 1024;       // must be a multiple of 256 KiB

std::string base64Url(const std::string &data)
{
    static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    size_t i = 0;
    for (; i + 2 < data.size(); i += 3) {
        unsigned v = (unsigned char)data[i] << 16 | (unsigned char)data[i + 1] << 8 | (unsigned char)data[i + 2];
        out += table[v >> 18]; out += table[(v >> 12) & 63]; out += table[(v >> 6) & 63]; out += table[v & 63];
    }
    if (i + 1 == data.size()) {
        unsigned v = (unsigned char)data[i] << 16;
        out += table[v >> 18]; out += table[(v >> 12) & 63];
    } else if (i + 2 == data.size()) {
        unsigned v = (unsigned char)data[i] << 16 | (unsigned char)data[i + 1] << 8;
        out += table[v >> 18]; out += table[(v >> 12) & 63]; out += table[(v >> 6) & 63];
    }
    return out;
}

std::string jsonEscape(const std::string &text)
{
    std::string out;
    for (unsigned char c : text) {
        if (c == '"' || c == '\\') { out += '\\'; out += (char)c; }
        else if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); out += b; }
        else out += (char)c;
    }
    return out;
}

// Value of a top-level-looking string member ("key": "value"), unescaped. Enough for Google's flat JSON.
bool jsonString(const std::string &json, const std::string &key, std::string &value)
{
    size_t pos = json.find("\"" + key + "\"");
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos);
    if (pos == std::string::npos) return false;
    pos = json.find('"', pos);
    if (pos == std::string::npos) return false;
    value.clear();
    for (++pos; pos < json.size() && json[pos] != '"'; ++pos) {
        if (json[pos] != '\\') { value += json[pos]; continue; }
        if (++pos >= json.size()) return false;
        switch (json[pos]) {
        case 'n': value += '\n'; break;
        case 't': value += '\t'; break;
        case 'r': value += '\r'; break;
        case 'u': value += '?'; pos += 4; break;      // not used by keys / ids / tokens
        default: value += json[pos];
        }
    }
    return pos < json.size();
}

bool readWhole(const std::string &path, std::string &data)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    data = ss.str();
    return true;
}

int64_t nowSeconds()
{
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
} // namespace

bool GoogleDriveUploader::loadServiceAccount(const std::string &jsonKeyPath, std::string &error)
{
    std::string json;
    if (!readWhole(jsonKeyPath, json)) { error = "cannot read " + jsonKeyPath; return false; }
    if (!jsonString(json, "client_email", m_email) || !jsonString(json, "private_key", m_privateKey)) {
        error = "client_email / private_key not found in " + jsonKeyPath;
        return false;
    }
    m_token.clear();
    m_tokenExpires = 0;
    return true;
}

HTTPFetchRequest GoogleDriveUploader::newRequest(const std::string &method, const std::string &url) const
{
    HTTPFetchRequest request;
    request.method = method;
    request.url = url;
    request.tlsBypass = m_tlsBypass;
    request.followRedirects = false;          // 308 is the answer "send the next piece", not a redirect
    request.timeoutSeconds = 60;
    return request;
}

std::string GoogleDriveUploader::makeJwt(std::string &error) const
{
    const int64_t now = nowSeconds();
    std::string head = base64Url("{\"alg\":\"RS256\",\"typ\":\"JWT\"}");
    std::string claims = base64Url("{\"iss\":\"" + jsonEscape(m_email) + "\",\"scope\":\"https://www.googleapis.com/auth/drive\","
                                   "\"aud\":\"" + kTokenUrl + "\",\"iat\":" + std::to_string(now) + ",\"exp\":" + std::to_string(now + 3600) + "}");
    const std::string input = head + "." + claims;

    BIO *bio = BIO_new_mem_buf(m_privateKey.data(), (int)m_privateKey.size());
    EVP_PKEY *key = bio ? PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr) : nullptr;
    if (bio) BIO_free(bio);
    if (!key) { error = "the private key of the service account cannot be read"; return std::string(); }

    std::string signature;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    size_t length = 0;
    if (ctx && EVP_DigestSignInit(ctx, nullptr, EVP_sha256(), nullptr, key) == 1 &&
        EVP_DigestSign(ctx, nullptr, &length, (const uint8_t *)input.data(), input.size()) == 1) {
        signature.resize(length);
        if (EVP_DigestSign(ctx, (uint8_t *)&signature[0], &length, (const uint8_t *)input.data(), input.size()) == 1)
            signature.resize(length);
        else
            signature.clear();
    }
    if (ctx) EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(key);
    if (signature.empty()) { error = "signing the token request failed"; return std::string(); }
    return input + "." + base64Url(signature);
}

bool GoogleDriveUploader::accessToken(std::string &token, std::string &error)
{
    if (!m_token.empty() && nowSeconds() < m_tokenExpires - 60) { token = m_token; return true; }
    if (m_email.empty()) { error = "loadServiceAccount() was not called"; return false; }
    const std::string jwt = makeJwt(error);
    if (jwt.empty()) return false;

    HTTPFetchRequest request = newRequest("POST", kTokenUrl);
    request.header("Content-Type", "application/x-www-form-urlencoded");
    request.body = "grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Ajwt-bearer&assertion=" + jwt;
    HTTPFetchResponse response = m_http.fetch(request);
    if (!response.completed()) { error = "token request: " + response.error; return false; }
    std::string value;
    if (response.status != 200 || !jsonString(response.body, "access_token", value)) {
        error = "token request answered " + std::to_string(response.status) + ": " + response.body.substr(0, 300);
        return false;
    }
    m_token = value;
    m_tokenExpires = nowSeconds() + 3500;
    token = m_token;
    return true;
}

DriveUploadResult GoogleDriveUploader::uploadFile(const std::string &path, const std::string &driveName, const std::string &mimeType)
{
    DriveUploadResult result;
    std::ifstream in(path, std::ios::binary);
    if (!in) { result.error = "cannot open " + path; return result; }
    in.seekg(0, std::ios::end);
    const uint64_t total = (uint64_t)in.tellg();
    in.seekg(0);

    std::string name = driveName;
    if (name.empty()) {
        const size_t slash = path.find_last_of("/\\");
        name = slash == std::string::npos ? path : path.substr(slash + 1);
    }

    std::string token;
    if (!accessToken(token, result.error)) return result;
    const std::string bearer = "Bearer " + token;

    // 1. start a resumable session
    HTTPFetchRequest start = newRequest("POST", kUploadUrl);
    start.header("Authorization", bearer);
    start.header("Content-Type", "application/json; charset=UTF-8");
    start.header("X-Upload-Content-Type", mimeType);
    start.header("X-Upload-Content-Length", std::to_string(total));
    start.body = "{\"name\":\"" + jsonEscape(name) + "\"" +
                 (m_folderId.empty() ? std::string() : ",\"parents\":[\"" + jsonEscape(m_folderId) + "\"]") + "}";
    HTTPFetchResponse started = m_http.fetch(start);
    result.status = started.status;
    const std::string *location = started.header("Location");
    if (!started.completed() || started.status != 200 || !location) {
        result.error = started.completed() ? "Drive refused the upload (" + std::to_string(started.status) + "): " + started.body.substr(0, 300)
                                           : "starting the upload: " + started.error;
        return result;
    }
    const std::string session = *location;

    // 2. send the file in pieces
    std::vector<char> buffer((size_t)(total < kChunk ? total : kChunk));
    uint64_t sent = 0;
    do {
        const size_t length = (size_t)((total - sent) < kChunk ? (total - sent) : kChunk);
        if (length) {
            in.read(buffer.data(), (std::streamsize)length);
            if ((size_t)in.gcount() != length) { result.error = "reading " + path + " failed"; return result; }
        }
        HTTPFetchResponse answer;
        for (int attempt = 0; attempt < 3; ++attempt) {
            HTTPFetchRequest piece = newRequest("PUT", session);       // the session URL carries its own credentials
            piece.header("Content-Range", length ? "bytes " + std::to_string(sent) + "-" + std::to_string(sent + length - 1) + "/" + std::to_string(total)
                                                 : std::string("bytes */0"));
            piece.body.assign(buffer.data(), length);
            piece.timeoutSeconds = 120;
            answer = m_http.fetch(piece);
            if (answer.completed() && answer.status < 500) break;
            std::this_thread::sleep_for(std::chrono::seconds(1 << attempt));
        }
        result.status = answer.status;
        sent += length;
        if (answer.status == 200 || answer.status == 201) {
            if (sent < total) { result.error = "Drive finished before the whole file was sent"; return result; }
            if (!jsonString(answer.body, "id", result.fileId)) { result.error = "the answer has no file id"; return result; }
            result.ok = true;
            return result;
        }
        if (answer.status != 308) {
            result.error = answer.completed() ? "upload piece answered " + std::to_string(answer.status) + ": " + answer.body.substr(0, 300)
                                              : "uploading: " + answer.error;
            return result;
        }
    } while (sent < total);
    result.error = "Drive did not confirm the upload";
    return result;
}

} // namespace rizweb
