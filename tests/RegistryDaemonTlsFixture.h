#pragma once
// Three exact-SAN leaves under one own test CA. Reuses existing certificate
// helpers without changing the two-leaf Social fixture or invoking openssl CLI.
#include "SocialTlsFixture.h"

namespace mmo_test::registry_daemon_tls {
class Fixtures {
public:
    Fixtures()
    {
        using namespace social_tls;
        std::array<unsigned char,12> random{};
        Require(RAND_bytes(random.data(),static_cast<int>(random.size()))==1);
        constexpr char hex[]="0123456789abcdef";
        std::string suffix;
        for (unsigned char byte:random) { suffix+=hex[byte>>4]; suffix+=hex[byte&15]; }
        directory_=std::filesystem::temp_directory_path()/("mmogame_registry_daemon_"+suffix);
        Require(std::filesystem::create_directory(directory_));
        auto rootKey=MakeKey();
        auto root=Certificate(rootKey.get(),1,"registry-daemon-fixture-root",nullptr,nullptr);
        ca_=(directory_/"ca.crt").string();
        SaveCertificate(ca_,root.get());
        for (unsigned node=1;node<=3;++node) {
            auto key=MakeKey();
            auto certificate=Certificate(key.get(),static_cast<long>(node+1),
                "node"+std::to_string(node)+".mmo.internal",root.get(),rootKey.get());
            const auto prefix=directory_/("node"+std::to_string(node));
            certificates_[node-1]=prefix.string()+".crt";
            keys_[node-1]=prefix.string()+".key";
            SaveCertificate(certificates_[node-1],certificate.get());
            Bio out(BIO_new_file(keys_[node-1].c_str(),"w"),BIO_free);
            Require(out && PEM_write_bio_PrivateKey(out.get(),key.get(),nullptr,nullptr,0,nullptr,nullptr)==1);
        }
    }
    ~Fixtures() { std::error_code ignored; std::filesystem::remove_all(directory_,ignored); }
    Fixtures(const Fixtures&)=delete;
    Fixtures& operator=(const Fixtures&)=delete;
    mmo::services::NodeTlsConfig Tls(unsigned node,uint32_t timeoutMs=1200) const
    {
        social_tls::Require(node>=1 && node<=3);
        return {node,node*100,node==1?0u:1u,ca_,certificates_[node-1],keys_[node-1],timeoutMs};
    }
    std::string Database(const std::string& name) const { return (directory_/(name+".db")).string(); }
private:
    std::filesystem::path directory_;
    std::string ca_;
    std::array<std::string,3> certificates_,keys_;
};
} // namespace mmo_test::registry_daemon_tls
