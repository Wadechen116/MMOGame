#pragma once
// Test-only CA + two exact-SAN node certificates, created in an own random
// temporary directory. No production credentials or external openssl CLI.
#include "NodeChannel.h"
#include <openssl/ec.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509v3.h>

#include <array>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>

namespace mmo_test::social_tls {

inline void Require(bool condition)
{ if (!condition) throw std::runtime_error("social TLS test certificate setup failed"); }
using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using Cert = std::unique_ptr<X509, decltype(&X509_free)>;
using Bio = std::unique_ptr<BIO, decltype(&BIO_free)>;

inline Key MakeKey()
{
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr), EVP_PKEY_CTX_free);
    Require(context && EVP_PKEY_keygen_init(context.get()) == 1);
    Require(EVP_PKEY_CTX_set_ec_paramgen_curve_nid(context.get(), NID_X9_62_prime256v1) == 1);
    EVP_PKEY* raw = nullptr;
    Require(EVP_PKEY_keygen(context.get(), &raw) == 1);
    return Key(raw, EVP_PKEY_free);
}
inline void Extension(X509* certificate, X509* issuer, int id, const char* text)
{
    X509V3_CTX context{};
    X509V3_set_ctx(&context, issuer, certificate, nullptr, nullptr, 0);
    std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> extension(
        X509V3_EXT_conf_nid(nullptr, &context, id, text), X509_EXTENSION_free);
    Require(extension && X509_add_ext(certificate, extension.get(), -1) == 1);
}
inline Cert Certificate(EVP_PKEY* key, long serial, const std::string& name, X509* issuer, EVP_PKEY* issuerKey)
{
    Cert certificate(X509_new(), X509_free);
    Require(certificate && X509_set_version(certificate.get(), 2) == 1);
    Require(ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), serial) == 1);
    Require(X509_gmtime_adj(X509_getm_notBefore(certificate.get()), -60) != nullptr);
    Require(X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 86400) != nullptr);
    Require(X509_set_pubkey(certificate.get(), key) == 1);
    X509_NAME* subject = X509_get_subject_name(certificate.get());
    Require(X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
        reinterpret_cast<const unsigned char*>(name.c_str()), -1, -1, 0) == 1);
    Require(X509_set_issuer_name(certificate.get(), issuer ? X509_get_subject_name(issuer) : subject) == 1);
    Extension(certificate.get(), issuer ? issuer : certificate.get(), NID_basic_constraints,
        issuer ? "critical,CA:FALSE" : "critical,CA:TRUE");
    Extension(certificate.get(), issuer ? issuer : certificate.get(), NID_key_usage,
        issuer ? "critical,digitalSignature" : "critical,keyCertSign,cRLSign");
    // R-30: RFC 5280 key identifiers. X509_V_FLAG_X509_STRICT (Python >= 3.13 create_default_context) rejects a CA
    // without Subject Key Identifier and a certificate without Authority Key Identifier. SKI first: the self-signed
    // root's AKI is taken from its own SKI.
    Extension(certificate.get(), issuer ? issuer : certificate.get(), NID_subject_key_identifier, "hash");
    Extension(certificate.get(), issuer ? issuer : certificate.get(), NID_authority_key_identifier, "keyid:always");
    if (issuer)
    {
        Extension(certificate.get(), issuer, NID_ext_key_usage, "serverAuth,clientAuth");
        Extension(certificate.get(), issuer, NID_subject_alt_name, ("DNS:" + name).c_str());
    }
    Require(X509_sign(certificate.get(), issuer ? issuerKey : key, EVP_sha256()) > 0);
    return certificate;
}
inline void SaveCertificate(const std::filesystem::path& path, X509* certificate)
{
    Bio out(BIO_new_file(path.string().c_str(), "w"), BIO_free);
    Require(out && PEM_write_bio_X509(out.get(), certificate) == 1);
}

class Fixtures {
public:
    Fixtures()
    {
        std::array<unsigned char, 12> random{};
        Require(RAND_bytes(random.data(), static_cast<int>(random.size())) == 1);
        constexpr char hex[] = "0123456789abcdef";
        std::string suffix;
        for (const auto byte : random) { suffix += hex[byte >> 4]; suffix += hex[byte & 15]; }
        directory_ = std::filesystem::temp_directory_path() / ("mmogame_social_tls_" + suffix);
        Require(std::filesystem::create_directory(directory_));
        auto rootKey = MakeKey();
        auto root = Certificate(rootKey.get(), 1, "social-fixture-root", nullptr, nullptr);
        ca_ = (directory_ / "ca.crt").string();
        SaveCertificate(ca_, root.get());
        for (unsigned node = 1; node <= 2; ++node)
        {
            auto key = MakeKey();
            auto certificate = Certificate(key.get(), static_cast<long>(node + 1),
                "node" + std::to_string(node) + ".mmo.internal", root.get(), rootKey.get());
            const auto prefix = directory_ / ("node" + std::to_string(node));
            certificates_[node - 1] = prefix.string() + ".crt";
            keys_[node - 1] = prefix.string() + ".key";
            SaveCertificate(certificates_[node - 1], certificate.get());
            Bio out(BIO_new_file(keys_[node - 1].c_str(), "w"), BIO_free);
            Require(out && PEM_write_bio_PrivateKey(out.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) == 1);
        }
    }
    Fixtures(const Fixtures&) = delete;
    Fixtures& operator=(const Fixtures&) = delete;
    ~Fixtures() { std::error_code ignored; std::filesystem::remove_all(directory_, ignored); }
    mmo::services::NodeTlsConfig Tls(unsigned node, uint32_t timeoutMs = 2500) const
    {
        Require(node == 1 || node == 2);
        return {node, node * 100, node == 1 ? 2u : 1u, ca_, certificates_[node - 1], keys_[node - 1], timeoutMs};
    }
private:
    std::filesystem::path directory_;
    std::string ca_;
    std::array<std::string, 2> certificates_, keys_;
};

} // namespace mmo_test::social_tls
