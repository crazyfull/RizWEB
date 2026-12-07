// Example: driveUpload KEY.json FILE [FOLDER_ID] [-bypass]
#include "clsGoogleDriveUploader.h"
#include <cstdio>
#include <cstring>

int main(int argc, char **argv)
{
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s service-account.json file [folderId] [-bypass]\n", argv[0]);
        return 2;
    }
    rizweb::GoogleDriveUploader drive;
    std::string error;
    if (!drive.loadServiceAccount(argv[1], error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    for (int i = 3; i < argc; ++i) {
        if (!std::strcmp(argv[i], "-bypass")) drive.setTlsBypass(true);
        else drive.setFolderId(argv[i]);
    }
    rizweb::DriveUploadResult result = drive.uploadFile(argv[2]);
    if (!result.ok) {
        std::fprintf(stderr, "FAILED (%d): %s\n", result.status, result.error.c_str());
        return 1;
    }
    std::printf("uploaded, Drive file id: %s\n", result.fileId.c_str());
    return 0;
}
