#pragma once
#include "PartyRewardFeedbackWire.h"
#include <array>
#include <cstdint>
namespace mmo::client {
// Presentation only: no character statistics, award arithmetic, or DB state.
// A transport callback carries its captured generation, never the latest one.
// At most256 IDs are retained. Lifetime exactly-once is a SERVER contract:
// replay/retry must retain the same per-session delivery sequence.
class PartyRewardFeedback {
public:
 enum class Result { Show, Quiet, Unavailable, Malformed, StaleSession, StaleSequence, Duplicate };
 bool Reset(uint64_t generation) {
  if (!generation || generation <= generation_) return false;
  generation_=generation;watermark_=0;used_=0;next_=0;ids_={};return true;
 }
 Result Accept(uint64_t generation,const PartyRewardFeedbackWire::Context& c,
               const void* bytes,std::size_t size,PartyRewardFeedbackWire::Receipt& display) {
  display={};
  if(!generation_ || generation!=generation_)return Result::StaleSession;
  if(!PartyRewardFeedbackWire::Allowed(c))return Result::Unavailable;
  PartyRewardFeedbackWire::Receipt r;
  if(!PartyRewardFeedbackWire::Decode(c,bytes,size,r))return Result::Malformed;
  if(r.sequence<=watermark_)return Result::StaleSequence;
  // Even a duplicate with a newer sequence advances the presentation watermark;
  // it must not permit delayed frames to appear subsequently.
  watermark_=r.sequence;
  for(std::size_t i=0;i<used_;++i)
   if(ids_[i].hi==r.requestHi && ids_[i].lo==r.requestLo)return Result::Duplicate;
  ids_[next_]={r.requestHi,r.requestLo};next_=(next_+1)%ids_.size();if(used_<ids_.size())++used_;
  display=r;return r.experience || r.gold ? Result::Show : Result::Quiet;
 }
 std::size_t RetainedCount() const { return used_; }
 uint64_t Watermark() const { return watermark_; }
private:
 struct Id { uint64_t hi=0,lo=0; };
 std::array<Id,256> ids_{};
 uint64_t generation_=0,watermark_=0;
 std::size_t used_=0,next_=0;
};
}
