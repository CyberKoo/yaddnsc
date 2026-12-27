//
// net — eager trust-directory snapshot loader implementation.
//

#include "trust_store.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <openssl/opensslv.h>
#include <openssl/safestack.h>
#include <openssl/x509.h>

namespace net::detail {
namespace {

#if OPENSSL_VERSION_NUMBER >= 0x30300000L
void free_object_stack(STACK_OF(X509_OBJECT) * stack) noexcept {
    sk_X509_OBJECT_pop_free(stack, X509_OBJECT_free);
}
#endif

}  // namespace

std::expected<void, IoError> load_trust_directory(X509_STORE& store, const std::filesystem::path& directory) {
    std::error_code error;
    std::filesystem::directory_iterator entry{directory, error};
    const std::filesystem::directory_iterator end;
    if (error) {
        return std::unexpected(IoError::CONNECTION_FAILED);
    }

    struct IndexedFile {
        std::uint64_t index;
        unsigned long hash;
        bool crl;
        std::filesystem::path path;
    };

    std::vector<IndexedFile> files;
    for (; entry != end; entry.increment(error)) {
        if (error) {
            return std::unexpected(IoError::CONNECTION_FAILED);
        }
        const std::string name = entry->path().filename().string();
        // OpenSSL's hash entries: hhhhhhhh.N (cert) or hhhhhhhh.rN (CRL).
        if (name.size() < 10 || name[8] != '.' || !std::all_of(name.begin(), name.begin() + 8, [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            })) {
            continue;
        }
        const std::string_view suffix{name.data() + 9, name.size() - 9};
        const auto digits = suffix.starts_with('r') ? suffix.substr(1) : suffix;
        if (digits.empty() || !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; })) {
            continue;
        }
        std::uint64_t index = 0;
        const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), index);
        if (parsed.ec != std::errc{} || (digits.size() > 1 && digits.front() == '0')) {
            continue;
        }
        unsigned long hash = 0;
        std::from_chars(name.data(), name.data() + 8, hash, 16);
        files.emplace_back(index, hash, suffix.starts_with('r'), entry->path());
    }
    if (error) {
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    std::ranges::sort(files, [](const IndexedFile& left, const IndexedFile& right) {
        if (left.hash != right.hash) {
            return left.hash < right.hash;
        }
        if (left.crl != right.crl) {
            return left.crl < right.crl;
        }
        return left.index < right.index;
    });

    bool has_bucket = false;
    unsigned long current_hash = 0;
    bool current_crl = false;
    std::uint64_t expected_index = 0;
    bool certificate_loaded = false;
    for (const auto& file : files) {
        if (!has_bucket || file.hash != current_hash || file.crl != current_crl) {
            has_bucket = true;
            current_hash = file.hash;
            current_crl = file.crl;
            expected_index = 0;
        }
        if (file.index != expected_index) {
            continue;
        }
        ++expected_index;
        const std::unique_ptr<X509_STORE, decltype(&X509_STORE_free)> staged{X509_STORE_new(), &X509_STORE_free};
        if (!std::filesystem::is_regular_file(file.path, error) || error || !staged ||
            X509_STORE_load_file(staged.get(), file.path.c_str()) != 1) {
            return std::unexpected(IoError::CONNECTION_FAILED);
        }
#if OPENSSL_VERSION_NUMBER >= 0x30300000L
        const std::unique_ptr<STACK_OF(X509_OBJECT), decltype(&free_object_stack)> objects{
            X509_STORE_get1_objects(staged.get()), &free_object_stack};
        if (!objects) {
            return std::unexpected(IoError::CONNECTION_FAILED);
        }
        const STACK_OF(X509_OBJECT)* view = objects.get();
#else
        const STACK_OF(X509_OBJECT)* view = X509_STORE_get0_objects(staged.get());
#endif
        for (int i = 0; i < sk_X509_OBJECT_num(view); ++i) {
            auto* object = sk_X509_OBJECT_value(view, i);
            if (!file.crl && X509_OBJECT_get_type(object) == X509_LU_X509) {
                X509* cert = X509_OBJECT_get0_X509(object);
                if (X509_subject_name_hash(cert) != file.hash || X509_STORE_add_cert(&store, cert) != 1) {
                    return std::unexpected(IoError::CONNECTION_FAILED);
                }
                certificate_loaded = true;
            } else if (file.crl && X509_OBJECT_get_type(object) == X509_LU_CRL) {
                X509_CRL* crl = X509_OBJECT_get0_X509_CRL(object);
                if (X509_NAME_hash(X509_CRL_get_issuer(crl)) != file.hash || X509_STORE_add_crl(&store, crl) != 1) {
                    return std::unexpected(IoError::CONNECTION_FAILED);
                }
            } else {
                return std::unexpected(IoError::CONNECTION_FAILED);
            }
        }
    }
    if (certificate_loaded) {
        return {};
    }
    return std::unexpected(IoError::CONNECTION_FAILED);
}

std::optional<std::vector<std::string>> discover_ca_directories() {
    const auto* env = std::getenv("SSL_CERT_DIR");
    if (env == nullptr || *env == '\0') {
        return std::nullopt;
    }

    std::vector<std::string> directories;
    std::string_view remaining(env);
    for (;;) {
        const auto separator = remaining.find(':');
        const auto directory = remaining.substr(0, separator);
        if (!directory.empty()) {
            directories.emplace_back(directory);
        }
        if (separator == std::string_view::npos) {
            break;
        }
        remaining.remove_prefix(separator + 1);
    }
    return directories;
}

}  // namespace net::detail
