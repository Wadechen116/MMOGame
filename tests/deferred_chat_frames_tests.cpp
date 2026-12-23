#include "../Server/Core/DeferredChatFrames.h"
#include <iostream>
#include <string>
struct Session { uint32_t sessionId;bool live=true;bool IsLive()const{return live;} };
using Queue=mmo::core::DeferredChatFrames<Session>;
static Queue::Frame frame(const std::string& s){return std::make_shared<const std::vector<char>>(s.begin(),s.end());}
static int checks=0;
#define CHECK(x) do{if(!(x)){std::cerr<<"FAIL "<<__LINE__<<" "#x<<'\n';return 1;}++checks;}while(0)
int main(){
 auto a=std::make_shared<Session>(Session{1}),b=std::make_shared<Session>(Session{2});
 std::vector<std::pair<Session*,std::string>> sent;
 auto sink=[&](Queue::Entry&& e){std::string data;for(auto& f:e.frames)data.append(f->data(),f->size());sent.emplace_back(e.session.get(),data);};
 Queue q;auto one=frame("frame-one"),two=frame("frame-two");q.Enqueue(a,one,sink);q.Enqueue(a,two,sink);q.Enqueue(b,one,sink);
 CHECK(sent.empty());CHECK(q.Recipients()==2);CHECK(q.Frames()==3);CHECK(q.Bytes()==one->size()*2+two->size());
 q.FlushFor(a,sink);CHECK(sent.size()==1);CHECK(sent[0].first==a.get());CHECK(sent[0].second=="frame-oneframe-two");CHECK(q.Recipients()==1);
 q.FlushAll(sink);CHECK(sent.size()==2);CHECK(sent[1].second=="frame-one");CHECK(q.Bytes()==0&&q.Frames()==0&&q.Recipients()==0);
 sent.clear();q.Enqueue(a,one,sink);q.FlushFor(a,sink);sent.emplace_back(a.get(),"heartbeat");CHECK(sent[0].second=="frame-one"&&sent[1].second=="heartbeat");
 Queue tiny({10,20,4,2});sent.clear();tiny.Enqueue(a,frame("123456"),sink);tiny.Enqueue(a,frame("ABCDEF"),sink);CHECK(sent.size()==1&&sent[0].second=="123456");tiny.FlushAll(sink);CHECK(sent[1].second=="ABCDEF");
 Queue total({20,10,100,10});sent.clear();total.Enqueue(a,frame("123456"),sink);total.Enqueue(b,frame("ABCDEF"),sink);CHECK(sent.size()==1);CHECK(total.Bytes()==6);total.FlushAll(sink);CHECK(sent.size()==2);
 Queue refs({100,100,1,10});sent.clear();refs.Enqueue(a,frame("a"),sink);refs.Enqueue(a,frame("b"),sink);CHECK(sent.size()==1&&sent[0].second=="a");refs.FlushAll(sink);CHECK(sent.size()==2);
 Queue recipients({100,100,100,1});sent.clear();recipients.Enqueue(a,one,sink);recipients.Enqueue(b,two,sink);CHECK(sent.size()==1&&sent[0].first==a.get());recipients.FlushAll(sink);CHECK(sent.size()==2);
 Queue oversized({2,2,2,2});sent.clear();oversized.Enqueue(a,one,sink);CHECK(sent.size()==1&&sent[0].second=="frame-one");CHECK(!oversized.Bytes());
 auto replacement=std::make_shared<Session>(Session{1});sent.clear();q.Enqueue(a,one,sink);a->live=false;q.Enqueue(replacement,two,sink);CHECK(sent.empty());CHECK(q.Frames()==1);q.Forget(a);q.FlushFor(a,sink);CHECK(sent.empty()&&q.Frames()==1);q.FlushFor(replacement,sink);CHECK(sent.size()==1&&sent[0].first==replacement.get()&&sent[0].second=="frame-two");
 sent.clear();q.Enqueue(replacement,one,sink);replacement->live=false;q.FlushAll(sink);CHECK(sent.empty()&&!q.Bytes());q.Enqueue(replacement,one,sink);CHECK(!q.Bytes());
 replacement->live=true;q.Enqueue(replacement,one,sink);q.Forget(replacement);CHECK(!q.Bytes()&&!q.Frames());q.Enqueue(b,one,sink);q.Clear();CHECK(!q.Bytes()&&!q.Frames());
 Queue disabled({0,0,0,0});sent.clear();disabled.Enqueue(b,one,sink);CHECK(sent.size()==1&&!disabled.Bytes());
 std::cout<<"PASS "<<checks<<" checks\n";
}
