//
// Native content fingerprint implementations (Mission 11 source decomposition).
//
// The whole-document content fingerprint is the identity every fingerprint
// verification in the native file capabilities compares against: file.read
// establishes it, file manipulation verifies it, and the stale-fingerprint
// recovery compares against it. It is one authoritative implementation shared
// by the file-manipulation, file-reading and file-search translation units and
// the regression tests, declared in native_capabilities.h and defined here in
// the capability namespace. Extracted unchanged from the consolidated native
// capability implementation through the established libcrypto boundary.
//

#include "alice/engine/native_capabilities.h"

#include <string>
#include <cctype>
#include <openssl/evp.h>

namespace alice::engine::capabilities
{
std::string contentFingerprint(const std::string& bytes)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digestLength = 0;

    EVP_MD_CTX* context = EVP_MD_CTX_new();

    if (context == nullptr)
        return std::string();

    EVP_DigestInit_ex(context, EVP_sha256(), nullptr);
    EVP_DigestUpdate(context, bytes.data(), bytes.size());
    EVP_DigestFinal_ex(context, digest, &digestLength);
    EVP_MD_CTX_free(context);

    static const char* hexadecimalDigits = "0123456789abcdef";

    std::string hex;
    hex.reserve(digestLength * 2);

    for (unsigned int index = 0; index < digestLength; ++index)
    {
        hex.push_back(hexadecimalDigits[(digest[index] >> 4) & 0x0f]);
        hex.push_back(hexadecimalDigits[digest[index] & 0x0f]);
    }

    return "sha256:" + hex;
}

bool verifyContentFingerprint(const std::string& bytes, const std::string& fingerprint,
                              std::string& message)
{
    message.clear();

    std::string algorithm;
    std::string digest;

    const std::size_t separator = fingerprint.find(':');

    if (separator == std::string::npos)
    {
        // A bare digest: its length names the algorithm.
        if (fingerprint.size() == 64)
            algorithm = "sha256";
        else
        {
            message = "the fingerprint is not a content fingerprint this capability can check";
            return false;
        }

        digest = fingerprint;
    }
    else
    {
        algorithm = fingerprint.substr(0, separator);
        digest = fingerprint.substr(separator + 1);

        for (char& character : algorithm)
            character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    }

    if (algorithm != "sha256")
    {
        message = "unsupported content fingerprint algorithm: " + algorithm +
                  "; this capability fingerprints documents with sha256";
        return false;
    }

    if (digest.size() != 64)
    {
        message = "invalid sha256 content fingerprint";
        return false;
    }

    for (char character : digest)
    {
        const bool hexadecimal = (character >= '0' && character <= '9') ||
                                 (character >= 'a' && character <= 'f') ||
                                 (character >= 'A' && character <= 'F');

        if (!hexadecimal)
        {
            message = "invalid sha256 content fingerprint";
            return false;
        }
    }

    std::string lowered = digest;

    for (char& character : lowered)
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));

    return contentFingerprint(bytes) == "sha256:" + lowered;
}

}