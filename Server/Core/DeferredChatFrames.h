#pragma once
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mmo::core {
// Game-thread-only pending normal chat. Immutable frames are shared until a tick or direct-send barrier.
// Byte/reference/recipient limits bound queue memory. Full budgets flush rather than dropping frames.
template<class Session> class DeferredChatFrames {
public:
    using Frame = std::shared_ptr<const std::vector<char>>;
    struct Entry { std::shared_ptr<Session> session; std::deque<Frame> frames; size_t bytes=0; };
    struct Limits { size_t perRecipient=64*1024, total=8*1024*1024, frames=65536, recipients=4096; };
    DeferredChatFrames() = default;
    explicit DeferredChatFrames(Limits limits) : limits_(limits) {}
    template<class Sink> void Enqueue(const std::shared_ptr<Session>& session,const Frame& frame,Sink&& sink) {
        if (!session || !session->IsLive() || !frame || frame->empty()) return;
        const auto id=session->sessionId;
        auto found=entries_.find(id);
        if (found!=entries_.end() && found->second.session.get()!=session.get()) Flush(id,sink);
        if (!limits_.recipients || !limits_.frames || frame->size()>limits_.perRecipient || frame->size()>limits_.total) {
            Flush(id,sink);
            Entry direct;direct.session=session;direct.frames.push_back(frame);direct.bytes=frame->size();sink(std::move(direct));return;
        }
        found=entries_.find(id);
        if (found!=entries_.end() && found->second.bytes>limits_.perRecipient-frame->size()) Flush(id,sink);
        if (totalBytes_>limits_.total-frame->size() || frameCount_>=limits_.frames ||
            (entries_.find(id)==entries_.end() && entries_.size()>=limits_.recipients)) FlushAll(sink);
        auto& entry=entries_[id];
        if (!entry.session) entry.session=session;
        entry.frames.push_back(frame);entry.bytes+=frame->size();totalBytes_+=frame->size();++frameCount_;
    }
    template<class Sink> void Flush(uint32_t id,Sink&& sink) {
        auto it=entries_.find(id);if(it==entries_.end())return;
        Entry entry=std::move(it->second);entries_.erase(it);
        totalBytes_-=entry.bytes;frameCount_-=entry.frames.size();
        if(entry.session && entry.session->IsLive()) sink(std::move(entry));
    }
    template<class Sink> void FlushFor(const std::shared_ptr<Session>& session,Sink&& sink) {
        if(!session)return;
        auto it=entries_.find(session->sessionId);
        if(it!=entries_.end() && it->second.session.get()==session.get()) Flush(session->sessionId,sink);
    }
    // A stale disconnect cannot erase a newer connection's pending entry.
    void Forget(const std::shared_ptr<Session>& session) {
        if(!session)return;
        auto it=entries_.find(session->sessionId);
        if(it==entries_.end() || it->second.session.get()!=session.get())return;
        totalBytes_-=it->second.bytes;frameCount_-=it->second.frames.size();entries_.erase(it);
    }
    template<class Sink> void FlushAll(Sink&& sink) { while(!entries_.empty())Flush(entries_.begin()->first,sink); }
    void Clear() { entries_.clear();totalBytes_=frameCount_=0; }
    size_t Bytes() const { return totalBytes_; }
    size_t Frames() const { return frameCount_; }
    size_t Recipients() const { return entries_.size(); }
private:
    Limits limits_;
    std::unordered_map<uint32_t,Entry> entries_;
    size_t totalBytes_=0,frameCount_=0;
};
} // namespace mmo::core
