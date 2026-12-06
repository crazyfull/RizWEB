#ifndef CLSGOOGLEDRIVEUPLOADER_H
#define CLSGOOGLEDRIVEUPLOADER_H
// Example: upload a file to Google Drive with a service account, built only on RizWEB's HTTP client.
// Not part of the library - copy it into your application. Needs RizWEB built with TLS (RIZWEB_ENABLE_TLS).
//
// Blocking: call it from a worker (web.offload(...)) or your own thread, never from a reactor thread.
// Large files are sent as a resumable upload in 8 MiB pieces, so the file is never held in memory as a whole.
#include "Client/clsHTTPFetcher.h"
#include <cstdint>
#include <string>

namespace rizweb {

struct DriveUploadResult
{
    bool ok = false;
    std::string fileId;                       // Drive id of the new file
    std::string error;                        // set when ok is false
    int status = 0;                           // last HTTP status
};

class GoogleDriveUploader
{
public:
    // Reads client_email and private_key from the service account JSON key file.
    bool loadServiceAccount(const std::string &jsonKeyPath, std::string &error);
    // Parent folder (share it with the service account's e-mail); empty = the service account's own Drive.
    void setFolderId(const std::string &folderId) { m_folderId = folderId; }
    // Name resolution / DoH of the underlying client (e.g. for networks where Google is filtered).
    HTTPFetcher &fetcher() { return m_http; }
    // Defaults for every request of this uploader.
    void setTlsBypass(bool enabled) { m_tlsBypass = enabled; }

    DriveUploadResult uploadFile(const std::string &path, const std::string &driveName = std::string(),
                                 const std::string &mimeType = "application/octet-stream");

private:
    bool accessToken(std::string &token, std::string &error);
    std::string makeJwt(std::string &error) const;
    HTTPFetchRequest newRequest(const std::string &method, const std::string &url) const;

    HTTPFetcher m_http;
    std::string m_email;
    std::string m_privateKey;
    std::string m_folderId;
    bool m_tlsBypass = false;
    std::string m_token;
    int64_t m_tokenExpires = 0;
};

} // namespace rizweb

#endif // CLSGOOGLEDRIVEUPLOADER_H
