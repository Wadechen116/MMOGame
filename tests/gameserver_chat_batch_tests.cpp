// H2 normal-chat batching in GameServer: one encode per chat, delivered with the next tick's outbox; every direct
// send/broadcast to the same recipient flushes its pending chat first (order kept); nested world-outbox chatPrefix
// barrier keeps cached Outbox* valid (R-04 H3); bounded, live-binding, disconnect fails closed. Also: the S2C chat
// wire struct is value-initialised, so the bytes after the strings' NUL are zero (no stack leak, deterministic).
// Real GameServer, the in-process fake transport of gameserver_combat_tests (copied: standalone executable).
#define MMO_GAMESERVER_TEST_SEAM 1
#define MMO_GAMESERVER_FAKE_NETWORK 1
// Compile the Gateway-authority calls of GameServer against the fake transport (scenario 7).
#ifndef MMO_USE_ASIO
#define MMO_USE_ASIO 1
#endif
#ifndef MMO_HAS_GATEWAY_INGRESS
#define MMO_HAS_GATEWAY_INGRESS 1
#endif

#include <Protocol.h>
#include <ClientReleaseRules.h>
#include "../Server/Network/GatewayIngress.h"
#include "../Server/Platform/Platform.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// ---------------------------------------------------------------- fake transport ----------------------------------

struct NetEvent {
    enum class Kind { Packet, Disconnect, GatewayPublish, GatewayClear } kind = Kind::Packet;
    uint32_t session = 0;
    PacketType type{};
    std::vector<char> payload;
};

struct NetLog {
    std::mutex mu;
    std::vector<NetEvent> events;
    void Add(NetEvent e) { std::lock_guard<std::mutex> lk(mu); events.push_back(std::move(e)); }
    size_t Mark() { std::lock_guard<std::mutex> lk(mu); return events.size(); }
    std::vector<NetEvent> Since(size_t mark)
    {
        std::lock_guard<std::mutex> lk(mu);
        return std::vector<NetEvent>(events.begin() + (std::ptrdiff_t)mark, events.end());
    }
};
static NetLog g_net;

static std::map<uint32_t,size_t> g_queueCalls;
static std::map<uint32_t,std::vector<std::vector<char>>> g_queueRaw;
class NetworkSession
{
public:
    explicit NetworkSession(uint32_t id) : sessionId(id) {}
    const uint32_t sessionId;
    std::atomic<bool> isConnected{true};
    std::atomic<bool> closeRequested{false};
    std::atomic<uint64_t> lastHeartbeat{0};
    bool authenticated = false;

    bool IsLive() const { return isConnected && !closeRequested.load(); }
    void MarkAuthenticated() { authenticated = true; }
    // Parses the byte stream into frames (a world-sync flush concatenates several) and records each one.
    void QueueSend(const void* data, size_t size)
    {
        if (!IsLive() || size == 0) return;
        ++g_queueCalls[sessionId];
        g_queueRaw[sessionId].emplace_back((const char*)data,(const char*)data+size);
        const char* p = (const char*)data;
        size_t at = 0;
        while (at + sizeof(PacketHeader) <= size) {
            PacketHeader h;
            std::memcpy(&h, p + at, sizeof(h));
            if (h.size > size-at-sizeof(h)) std::abort();
            NetEvent e;
            e.session = sessionId;
            e.type = h.type;
            e.payload.assign(p + at + sizeof(h), p + at + sizeof(h) + h.size);
            g_net.Add(std::move(e));
            at += sizeof(h) + h.size;
        }
    }
    void Disconnect()
    {
        if (closeRequested.exchange(true)) return;
        NetEvent e;
        e.kind = NetEvent::Kind::Disconnect;
        e.session = sessionId;
        g_net.Add(std::move(e));
    }
};

class NetworkManager
{
public:
    static NetworkManager& GetInstance() { static NetworkManager m; return m; }
    bool Initialize(uint16_t) { return true; }
    bool ConfigureGatewayIngress(const mmo::net::GatewayIngressConfig&) { return true; }
    void PublishGatewayAuthority(const mmo::net::GatewayAuthoritySnapshot& s)
    {
        NetEvent e;
        e.kind = NetEvent::Kind::GatewayPublish;
        e.session = s.ready ? 1u : 0u;
        g_net.Add(std::move(e));
    }
    void ClearGatewayAuthority()
    {
        NetEvent e;
        e.kind = NetEvent::Kind::GatewayClear;
        g_net.Add(std::move(e));
    }
    // Dispatches queued connects / inputs / disconnects in order, then reports sessions the server closed.
    void Update()
    {
        std::vector<Input> work;
        work.swap(inputs_);
        for (auto& in : work) {
            auto it = sessions_.find(in.session);
            if (it == sessions_.end()) continue;
            auto s = it->second;
            if (in.kind == Input::Kind::Connect) { if (onConnect) onConnect(s); continue; }
            if (in.kind == Input::Kind::Disconnect) {
                s->isConnected = false;
                sessions_.erase(it);
                if (onDisconnect) onDisconnect(s);
                continue;
            }
            if (!s->IsLive()) continue;
            if (onReceive) onReceive(s, in.type, in.payload.data(), in.payload.size());
        }
        for (auto it = sessions_.begin(); it != sessions_.end();) {
            if (it->second->closeRequested.load()) {
                auto s = it->second;
                s->isConnected = false;
                it = sessions_.erase(it);
                if (onDisconnect) onDisconnect(s);
            } else ++it;
        }
    }
    void WaitForEvents(uint32_t) {}
    void Shutdown() { sessions_.clear(); }
    void Broadcast(const void* data, size_t size, uint32_t excludeId = 0)
    {
        for (auto& kv : sessions_)
            if (kv.first != excludeId && kv.second->IsLive()) kv.second->QueueSend(data, size);
    }
    void SendTo(uint32_t id, const void* data, size_t size) { if (auto s = GetSession(id)) s->QueueSend(data, size); }
    std::shared_ptr<NetworkSession> GetSession(uint32_t id)
    {
        auto it = sessions_.find(id);
        return it == sessions_.end() ? nullptr : it->second;
    }

    // ---- test driver ----
    uint32_t Connect()
    {
        const uint32_t id = nextId_++;
        auto s = std::make_shared<NetworkSession>(id);
        s->lastHeartbeat = mmo::platform::NowMs();
        sessions_[id] = s;
        inputs_.push_back({ Input::Kind::Connect, id, {}, {} });
        // Release gate: every connection handshakes first (a valid C2S_ClientHello, exact release and build).
        ClientReleaseRules::HelloBytes hello{};
        ClientReleaseRules::EncodeHello(ClientReleaseRules::Hello(), hello);
        inputs_.push_back({ Input::Kind::Packet, id, PacketType::C2S_ClientHello, std::vector<char>(hello.begin(), hello.end()) });
        return id;
    }
    template <typename T>
    void Inject(uint32_t id, PacketType type, const T& payload)
    {
        Input in{ Input::Kind::Packet, id, type, {} };
        in.payload.assign((const char*)&payload, (const char*)&payload + sizeof(T));
        inputs_.push_back(std::move(in));
    }
    void InjectDisconnect(uint32_t id) { inputs_.push_back({ Input::Kind::Disconnect, id, {}, {} }); }

    std::function<void(std::shared_ptr<NetworkSession>)> onConnect;
    std::function<void(std::shared_ptr<NetworkSession>, PacketType, const char*, size_t)> onReceive;
    std::function<void(std::shared_ptr<NetworkSession>)> onDisconnect;

private:
    struct Input {
        enum class Kind { Connect, Packet, Disconnect } kind;
        uint32_t session;
        PacketType type;
        std::vector<char> payload;
    };
    std::map<uint32_t, std::shared_ptr<NetworkSession>> sessions_;
    std::vector<Input> inputs_;
    uint32_t nextId_ = 1;
};

#include "GameServer.h"
#include <iostream>
// Fills a large stack region with `v` so a later uninitialised local in HandleChat would likely inherit it.
#if defined(_MSC_VER)
__declspec(noinline)
#else
__attribute__((noinline))
#endif
static void PoisonStack(unsigned char v){volatile unsigned char junk[64*1024];for(size_t i=0;i<sizeof(junk);++i)junk[i]=v;(void)junk[v];}
struct GameServerTestPeer {
 static GameServer& gs(){return GameServer::GetInstance();}
 static std::shared_ptr<NetworkSession> Add(bool accepted=true) {
  auto& net=NetworkManager::GetInstance();auto id=net.Connect();auto s=net.GetSession(id);
  auto* p=PlayerManager::GetInstance().CreatePlayer(id,id);p->characterCreated=accepted;p->characterDbId=id;p->hp=100;
  mmo::platform::CopyStr(p->name,"peer");
  auto& h=gs().helloStates[id];h.session=s;h.phase=accepted?GameServer::HelloPhase::Accepted:GameServer::HelloPhase::AwaitHello;
  h.acceptedClientBuild=ClientReleaseRules::kClientBuildId;
  if(accepted)Place(s,50,50);
  return s;
 }
 static void Place(const std::shared_ptr<NetworkSession>& s,float x,float y){
  auto* p=PlayerManager::GetInstance().GetPlayer(s->sessionId);p->x=x;p->y=y;
  auto k=mmo::core::MakeKey(mmo::core::EntityKind::Player,s->sessionId);gs().aoi.Upsert(k,x,y);gs().interest.AddObserver(k);
 }
 static void Tick(){gs().FlushWorldSync();}
 static void Chat(const std::shared_ptr<NetworkSession>& s,const char* text,uint8_t channel=0){
  C2S_Chat c{};c.channel=channel;mmo::platform::CopyStr(c.message,text);gs().HandleChat(s,(const char*)&c,sizeof(c));
 }
 static void Aoi(bool yes){gs().chatScope=yes?GameServer::Options::ChatScope::Aoi:GameServer::Options::ChatScope::Legacy;}
 static size_t Pending(){return gs().pendingNormalChat.Frames();}
 static void Immediate(const std::shared_ptr<NetworkSession>& s){uint8_t ack=1;gs().SendPacket(s,PacketType::S2C_HeartbeatAck,&ack,sizeof(ack));}
 static void Broadcast(){S2C_Error error{};error.errorCode=456;gs().BroadcastPacket(PacketType::S2C_Error,&error,sizeof(error));}
 static void Combat(const std::shared_ptr<NetworkSession>& s){S2C_Error error{};error.errorCode=457;gs().SendToSubjectAndObservers(s->sessionId,PacketType::S2C_Error,&error,sizeof(error));}
 static void Wide(const std::shared_ptr<NetworkSession>& s){std::array<uint8_t,sizeof(PacketHeader)+1> f{};PacketHeader h{};h.type=PacketType::S2C_HeartbeatAck;h.size=1;std::memcpy(f.data(),&h,sizeof(h));f.back()=1;gs().QueueWideFrame(s,f);}
 static const void* Box(const std::shared_ptr<NetworkSession>& s){return &gs().outbox[s->sessionId];}
 static void CachedFramed(const std::shared_ptr<NetworkSession>& s,const void* address){
  auto* box=const_cast<GameServer::Outbox*>(static_cast<const GameServer::Outbox*>(address));uint8_t ack=1;
  gs().SendFramed(s,PacketType::S2C_HeartbeatAck,&ack,sizeof(ack),&box);
 }
 static void Merge(){gs().batching=true;gs().MergePendingChatIntoOutbox();}
 static void Finish(){gs().batching=false;gs().FlushOutbox();}
 static void Forget(const std::shared_ptr<NetworkSession>& s){gs().pendingNormalChat.Forget(s);}
 static void Known(const std::shared_ptr<NetworkSession>& s,const std::vector<char>& frame){auto f=std::make_shared<const std::vector<char>>(frame);gs().QueueNormalChat(s,f);}
};
using P=GameServerTestPeer;
static int passed=0,failed=0;
#define CHECK(x) do{if(x)++passed;else{++failed;std::cerr<<"FAIL "<<__LINE__<<" "#x<<'\n';}}while(0)
static void Clear(){g_queueCalls.clear();g_queueRaw.clear();g_net.events.clear();}
static std::vector<NetEvent> Events(const std::shared_ptr<NetworkSession>& s){std::vector<NetEvent> r;for(auto& e:g_net.events)if(e.kind==NetEvent::Kind::Packet&&e.session==s->sessionId)r.push_back(e);return r;}
static int Count(const std::shared_ptr<NetworkSession>& s,PacketType type){int n=0;for(auto& e:Events(s))if(e.type==type)++n;return n;}
int main(){
 auto a=P::Add(),b=P::Add(),distantPeer=P::Add(),unaccepted=P::Add(false);P::Place(distantPeer,400,400);P::Tick();Clear();
 P::Chat(a,"one");P::Chat(a,"two");CHECK(P::Pending()==6);CHECK(g_queueCalls.empty());P::Tick();
 for(auto s:{a,b,distantPeer}){CHECK(g_queueCalls[s->sessionId]==1);CHECK(Count(s,PacketType::S2C_ChatMessage)==2);}
 CHECK(g_queueCalls.count(unaccepted->sessionId)==0);CHECK(P::Pending()==0);
 auto av=Events(a),bv=Events(b),fv=Events(distantPeer);CHECK(av.size()==2&&bv.size()==2&&fv.size()==2);
 for(size_t i=0;i<2;++i){CHECK(av[i].payload==bv[i].payload&&av[i].payload==fv[i].payload);S2C_ChatMessage m{};std::memcpy(&m,av[i].payload.data(),sizeof(m));CHECK(m.channel==0&&m.senderId==a->sessionId);CHECK(std::string(m.message)==(i?"two":"one"));}
 P::Aoi(true);Clear();P::Chat(a,"near");P::Tick();CHECK(Count(a,PacketType::S2C_ChatMessage)==1);CHECK(Count(b,PacketType::S2C_ChatMessage)==1);CHECK(!Count(distantPeer,PacketType::S2C_ChatMessage));CHECK(!Count(unaccepted,PacketType::S2C_ChatMessage));
 // Actual core direct-send entry points must flush same-recipient pending chat first.
 Clear();P::Chat(a,"direct");P::Immediate(a);auto e=Events(a);CHECK(e.size()==2&&e[0].type==PacketType::S2C_ChatMessage&&e[1].type==PacketType::S2C_HeartbeatAck);P::Tick();
 Clear();P::Chat(a,"wide");P::Wide(a);e=Events(a);CHECK(e.size()==2&&e[0].type==PacketType::S2C_ChatMessage&&e[1].type==PacketType::S2C_HeartbeatAck);P::Tick();
 Clear();P::Chat(a,"combat");P::Combat(a);for(auto s:{a,b}){e=Events(s);CHECK(e.size()==2&&e[0].type==PacketType::S2C_ChatMessage&&e[1].type==PacketType::S2C_Error);}P::Tick();
 Clear();P::Chat(a,"broadcast");P::Broadcast();for(auto s:{a,b}){e=Events(s);CHECK(e.size()==2&&e[0].type==PacketType::S2C_ChatMessage&&e[1].type==PacketType::S2C_Error);}P::Tick();
 // Nested direct send after chat was merged into a world batch: the cached outbox stays valid and prefix wins.
 Clear();P::Chat(a,"nested");P::Merge();const auto* cached=P::Box(a);P::Wide(a);CHECK(P::Box(a)==cached);P::CachedFramed(a,cached);P::Finish();e=Events(a);CHECK(e.size()==3&&e[0].type==PacketType::S2C_ChatMessage&&e[1].type==PacketType::S2C_HeartbeatAck&&e[2].type==PacketType::S2C_HeartbeatAck);
 // Non-normal client channels do not acquire chat deferred storage or broadcast another member's text.
 for(uint8_t channel:{uint8_t(ChatChannel::Guild),uint8_t(ChatChannel::Whisper),uint8_t(ChatChannel::System),uint8_t(ChatChannel::Party)}){
  Clear();P::Chat(a,"refused",channel);CHECK(P::Pending()==0);CHECK(Count(a,PacketType::S2C_Error)==1);CHECK(!Count(b,PacketType::S2C_ChatMessage));
 }
 // Byte-exact known frame including zero tail, (HandleChat's own tail is covered by the Task B check below).
 S2C_ChatMessage m{};m.channel=0;m.senderId=77;mmo::platform::CopyStr(m.senderName,"known");mmo::platform::CopyStr(m.message,"payload");PacketHeader h{};h.type=PacketType::S2C_ChatMessage;h.size=sizeof(m);std::vector<char> f(sizeof(h)+sizeof(m));std::memcpy(f.data(),&h,sizeof(h));std::memcpy(f.data()+sizeof(h),&m,sizeof(m));
 Clear();P::Known(a,f);P::Tick();CHECK(g_queueRaw[a->sessionId].size()==1&&g_queueRaw[a->sessionId][0]==f);
 Clear();P::Known(b,f);b->isConnected=false;P::Tick();CHECK(!g_queueCalls.count(b->sessionId));
 Clear();P::Known(a,f);P::Forget(a);P::Tick();CHECK(!g_queueCalls.count(a->sessionId));
 // Task B: S2C_ChatMessage tail bytes (after each string's NUL) are zero and identical across differing prior stack.
 {
  std::vector<std::vector<char>> seen;
  for(unsigned char poison:{(unsigned char)0xAB,(unsigned char)0x5C}){
   Clear();PoisonStack(poison);P::Chat(a,"hi");P::Tick();
   bool got=false;
   for(auto& ev:Events(a))if(ev.type==PacketType::S2C_ChatMessage&&ev.payload.size()==sizeof(S2C_ChatMessage)){
    got=true;S2C_ChatMessage m{};std::memcpy(&m,ev.payload.data(),sizeof(m));
    bool zero=true;
    for(size_t i=std::strlen(m.message)+1;i<sizeof(m.message);++i)if(m.message[i])zero=false;
    for(size_t i=std::strlen(m.senderName)+1;i<sizeof(m.senderName);++i)if(m.senderName[i])zero=false;
    CHECK(zero);seen.push_back(ev.payload);
   }
   CHECK(got);
  }
  CHECK(seen.size()==2&&seen[0]==seen[1]);
 }
 std::cout<<"PASS "<<passed<<" FAIL "<<failed<<'\n';return failed?1:0;
}
