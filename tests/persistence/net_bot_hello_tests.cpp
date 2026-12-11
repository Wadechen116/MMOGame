// Linux socket-spy regression for the real bot event loop, not a gameplay/load benchmark.
#define main net_bot_load_program_main
#include "net_bot_load.cpp"
#undef main
#include <stdexcept>

namespace {
void Require(bool ok,const char* message) { if (!ok) throw std::runtime_error(message); }
void Exact(sock_t fd,void* data,size_t size) {
    auto* p=static_cast<char*>(data);
    while (size) { const auto n=recv(fd,p,size,0); Require(n>0,"socket frame truncated"); p+=n; size-=size_t(n); }
}
PacketHeader Header(sock_t fd) { PacketHeader h{}; Exact(fd,&h,sizeof h); Require(h.size<=4096,"excessive frame"); return h; }
void Case(uint8_t status,uint32_t release,uint32_t build,bool accept) {
    sock_t listener=socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
    Require(listener!=kBadSock,"listener socket");
    sockaddr_in address{}; address.sin_family=AF_INET; address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    Require(bind(listener,reinterpret_cast<sockaddr*>(&address),sizeof address)==0,"bind");
    Require(listen(listener,1)==0,"listen");
    socklen_t length=sizeof address;
    Require(getsockname(listener,reinterpret_cast<sockaddr*>(&address),&length)==0,"getsockname");
    Config config; RunShared shared(1); shared.cfg=&config; shared.port=ntohs(address.sin_port);
    shared.password="socket-spy-secret"; shared.runStartUs=NowUs();
    BotThread bots(shared,0,1); std::thread thread([&]{bots.Run();});
    sock_t peer=kBadSock;
    struct Cleanup {
        BotThread& bots; std::thread& thread; sock_t& peer; sock_t listener;
        ~Cleanup() { bots.quit=true; thread.join(); if(peer!=kBadSock) CloseSock(peer); CloseSock(listener); }
    } cleanup{bots,thread,peer,listener};
    peer=accept4(listener,nullptr,nullptr,SOCK_CLOEXEC); Require(peer!=kBadSock,"accept");
    timeval timeout{2,0}; setsockopt(peer,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof timeout);
    const auto hello=Header(peer); Require(hello.type==PacketType::C2S_ClientHello && hello.size==12,"first frame must be Hello");
    ClientReleaseRules::HelloBytes helloBytes{}; Exact(peer,helloBytes.data(),helloBytes.size());
    C2S_ClientHello decoded{}; Require(ClientReleaseRules::DecodeHello(helloBytes.data(),helloBytes.size(),decoded),"hello decode");
    Require(ClientReleaseRules::Classify(decoded)==ClientHelloResultCode::Ok,"hello build identity");
    pollfd fd{}; fd.fd=peer; fd.events=POLLIN;
    Require(poll(&fd,1,100)==0,"credentials sent while Hello is withheld");
    ClientReleaseRules::ResultBytes reply{}; reply[0]=status;
    ClientReleaseRules::detail::Write32(reply.data()+1,release); ClientReleaseRules::detail::Write32(reply.data()+5,build);
    const PacketHeader result{PacketType::S2C_HelloResult,uint32_t(reply.size())};
    std::string frame(reinterpret_cast<const char*>(&result),sizeof result);
    frame.append(reinterpret_cast<const char*>(reply.data()),reply.size());
    Require(send(peer,frame.data(),frame.size(),MSG_NOSIGNAL)==ssize_t(frame.size()),"reply send");
    if (accept) {
        const auto next=Header(peer); Require(next.type==PacketType::C2S_Register && next.size==sizeof(C2S_Register),"accepted Hello must unlock Register");
        C2S_Register body{}; Exact(peer,&body,sizeof body);
        Require(std::string(body.username)=="bot0","register actor");
    } else {
        char byte{}; Require(recv(peer,&byte,1,0)==0,"refused/mismatched Hello must close without credentials");
    }
}
}
int main() {
    try {
        Case(0,ClientReleaseRules::kReleaseProtocolVersion,ClientReleaseRules::kClientBuildId,true);
        Case(1,1,2,false); Case(2,1,1,false); Case(0,2,1,false); Case(0,1,2,false); Case(3,1,1,false);
        std::puts("net bot Hello socket spy: 6 cases PASS"); return 0;
    } catch (const std::exception& error) { std::fprintf(stderr,"bot Hello test: %s\n",error.what()); return 1; }
}
