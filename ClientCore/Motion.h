#pragma once

#include "MotionRules.h"
#include "MovementRules.h"
#include "Constants.h"
#include <array>
#include <deque>
#include <limits>
#include <optional>
#include <unordered_set>
#include <vector>

namespace mmo::client {
struct Point { float x = 0,y = 0; };
inline bool Newer(uint32_t value,uint32_t previous)
{ return value != previous && uint32_t(value-previous) < 0x80000000u; }
inline uint64_t EntityKey(const MotionEntity& value)
{ return uint64_t(value.kind)<<32 | value.id; }

// One bounded in-flight batch. Never expose a partial keyframe to the UI.
class SnapshotAssembler {
public:
    enum class Result { Invalid,Pending,Complete,Ignored };
    Result Push(const char* bytes,size_t size)
    {
        if (!MotionRules::Snapshot(bytes,size)) return Result::Invalid;
        S2C_WorldSnapshot header{}; std::memcpy(&header,bytes,sizeof header);
        if (completed_ && !Newer(header.serverTick,lastTick_)) return Result::Ignored;
        if (!active_ || header.serverTick != tick_) {
            if (active_ && !Newer(header.serverTick,tick_)) return Result::Ignored;
            ResetPending(); active_ = true; tick_ = header.serverTick;
            count_ = header.partCount; flags_ = header.flags;
        }
        if (header.partCount != count_ || header.flags != flags_) { ResetPending(); return Result::Invalid; }
        std::vector<MotionEntity> entries(header.count);
        if (header.count) std::memcpy(entries.data(),bytes+sizeof header,size_t(header.count)*sizeof(MotionEntity));
        auto& part = parts_[header.partIndex];
        if (part) {
            if (part->size() != entries.size() || (!entries.empty() &&
                std::memcmp(part->data(),entries.data(),entries.size()*sizeof(MotionEntity)))) {
                ResetPending(); return Result::Invalid;
            }
            return Result::Ignored;
        }
        part = std::move(entries); ++received_;
        if (received_ != count_) return Result::Pending;
        std::vector<MotionEntity> assembled; std::unordered_set<uint64_t> identities;
        for (size_t i = 0; i < count_; ++i) for (const auto& entry : *parts_[i]) {
            if (!identities.insert(EntityKey(entry)).second) { ResetPending(); return Result::Invalid; }
            assembled.push_back(entry);
        }
        batch_ = std::move(assembled); lastTick_ = tick_; keyframe_ = flags_ == 1; completed_ = true;
        ResetPending(); return Result::Complete;
    }
    const std::vector<MotionEntity>& Batch() const { return batch_; }
    // A relocation invalidates partial frames, while ticks already observed
    // remain a floor. The relocation packet itself carries no server tick.
    void DiscardPending()
    {
        if (active_) { lastTick_ = tick_; completed_ = true; }
        ResetPending(); batch_.clear(); keyframe_ = false;
    }
    uint32_t Tick() const { return lastTick_; }
    bool Keyframe() const { return keyframe_; }
private:
    void ResetPending() { for (auto& part : parts_) part.reset(); active_ = false; received_ = 0; }
    std::array<std::optional<std::vector<MotionEntity>>,MotionRules::MaxParts> parts_;
    std::vector<MotionEntity> batch_;
    uint32_t tick_ = 0,lastTick_ = 0;
    uint16_t count_ = 0,received_ = 0;
    uint8_t flags_ = 0;
    bool active_ = false,completed_ = false,keyframe_ = false;
};

class SelfPrediction {
public:
    void Reset(Point position,uint64_t now,float width,float height)
    {
        position_ = position; offset_ = {}; budget_.Reset(now); pending_.clear();
        width_ = width; height_ = height; next_ = 0; ack_ = 0; correctionAt_ = now;
    }
    void Reposition(Point position,uint64_t now,float width,float height)
    {
        const auto sent = next_;
        Reset(position,now,width,height);
        // The server retains the connection's sequence watermark. Retire all
        // inputs sent before relocation so their late acks cannot rewind pose.
        next_ = ack_ = sent;
    }
    std::optional<C2S_MoveInput> Move(Point target,uint8_t direction,uint64_t now,int hp)
    {
        if (pending_.size() >= 128 || next_ == std::numeric_limits<uint32_t>::max() || direction > 3 ||
            !MotionRules::Position(target.x,target.y)) return std::nullopt;
        if (!MovementRules::Move(budget_,position_.x,position_.y,target.x,target.y,now,hp,PLAYER_MOVE_SPEED,
                                 0.5f,0.5f,width_-0.5f,height_-0.5f)) return std::nullopt;
        C2S_MoveInput input{++next_,target.x,target.y,direction,uint16_t(now)};
        pending_.push_back({input,now}); return input;
    }
    bool Acknowledge(const S2C_SelfAck& ack,uint64_t now,int hp)
    {
        if (!MotionRules::Valid(ack) || !ack.ackSeq || ack.ackSeq > next_) return false;
        if (ack.ackSeq <= ack_) return true;
        const Point before = Presented(now);
        uint64_t acknowledgedAt = now;
        while (!pending_.empty() && pending_.front().input.seq <= ack.ackSeq) {
            acknowledgedAt = pending_.front().time; pending_.pop_front();
        }
        ack_ = ack.ackSeq; position_ = {ack.x,ack.y}; budget_.Reset(acknowledgedAt);
        for (const auto& input : pending_) {
            if (!MovementRules::Move(budget_,position_.x,position_.y,input.input.x,input.input.y,input.time,hp,
                                     PLAYER_MOVE_SPEED,0.5f,0.5f,width_-0.5f,height_-0.5f)) return false;
        }
        offset_ = {before.x-position_.x,before.y-position_.y}; correctionAt_ = now;
        if (std::hypot(offset_.x,offset_.y) > 0.5f) offset_ = {};
        return true;
    }
    Point Predicted() const { return position_; }
    Point Presented(uint64_t now) const
    {
        const double factor = std::exp(-double(now >= correctionAt_ ? now-correctionAt_ : 0)/90.0);
        return {float(position_.x+offset_.x*factor),float(position_.y+offset_.y*factor)};
    }
    size_t Pending() const { return pending_.size(); }
    uint32_t LastAck() const { return ack_; }
private:
    struct Input { C2S_MoveInput input; uint64_t time; };
    std::deque<Input> pending_;
    MovementRules::Budget budget_;
    Point position_,offset_;
    float width_ = 100,height_ = 100;
    uint32_t next_ = 0,ack_ = 0;
    uint64_t correctionAt_ = 0;
};

// Timestamped authoritative remote samples. The caller owns AOI membership;
// this class never creates an entity or extends its lifetime.
class RemoteTrack {
public:
    void Push(Point point,uint64_t time)
    {
        if (!samples_.empty() && time < samples_.back().time) return;
        if (!samples_.empty() && time == samples_.back().time) samples_.pop_back();
        if (!samples_.empty() && std::hypot(point.x-samples_.back().point.x,point.y-samples_.back().point.y) > 3.0f)
            samples_.clear();
        samples_.push_back({point,time}); while (samples_.size() > 32) samples_.pop_front();
    }
    Point At(uint64_t renderTime,Point fallback) const
    {
        if (samples_.empty()) return fallback;
        if (renderTime <= samples_.front().time) return samples_.front().point;
        for (size_t i = 1; i < samples_.size(); ++i) if (renderTime <= samples_[i].time) {
            const auto& a = samples_[i-1]; const auto& b = samples_[i];
            const double weight = double(renderTime-a.time)/double(b.time-a.time);
            return {float(a.point.x+(b.point.x-a.point.x)*weight),float(a.point.y+(b.point.y-a.point.y)*weight)};
        }
        const auto& last = samples_.back();
        if (samples_.size() < 2) return last.point;
        const auto& before = samples_[samples_.size()-2];
        const uint64_t period = last.time-before.time;
        if (!period) return last.point;
        const double weight = double(std::min<uint64_t>(100,renderTime-last.time))/double(period);
        double dx = (last.point.x-before.point.x)*weight,dy = (last.point.y-before.point.y)*weight;
        const double distance = std::hypot(dx,dy);
        if (distance > 0.3) { dx *= 0.3/distance; dy *= 0.3/distance; }
        return {float(last.point.x+dx),float(last.point.y+dy)};
    }
private:
    struct Sample { Point point; uint64_t time; };
    std::deque<Sample> samples_;
};
} // namespace mmo::client
