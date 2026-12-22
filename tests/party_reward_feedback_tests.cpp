#include "PartyRewardFeedback.h"
#include <cstdio>
#include <limits>
using namespace PartyRewardFeedbackWire;
int main(){
 unsigned checks=0,failed=0;
#define CHECK(x) do{++checks;if(!(x)){++failed;std::printf("FAIL %d: %s\n",__LINE__,#x);}}while(false)
 Context c{2,17,1,true,true,true}; Receipt r{3,0x0102030405060708ULL,9,1,uint64_t(INT64_MAX),UINT32_MAX},out;
 Bytes b;CHECK(Encode(c,r,b));CHECK(b[0]==1&&b[4]==8&&b[11]==1&&b[20]==1&&b[36]==255);
 CHECK(Decode(c,b.data(),b.size(),out));CHECK(out.experience==r.experience&&out.gold==r.gold&&out.flags==3);
 for(std::size_t n=0;n<45;++n)if(n!=40){out=r;CHECK(!Decode(c,b.data(),n,out));CHECK(out.sequence==0);}
 CHECK(!Decode(c,nullptr,40,out));
 for(unsigned i=0;i<7;++i){auto bad=c;switch(i){case 0:bad.acceptedBuild=1;break;case 1:bad.acceptedBuild=3;break;case 2:bad.schema=16;break;case 3:bad.negotiatedVersion=0;break;case 4:bad.current=false;break;case 5:bad.live=false;break;case 6:bad.entered=false;break;}CHECK(!Encode(bad,r,b));CHECK(!Decode(bad,b.data(),40,out));}
 CHECK(Encode(c,r,b));auto bad=b;bad[0]=2;CHECK(!Decode(c,bad.data(),40,out));bad=b;bad[2]=4;CHECK(!Decode(c,bad.data(),40,out));
 auto rr=r;rr.experience=uint64_t(INT64_MAX)+1;CHECK(!Encode(c,rr,b));rr=r;rr.sequence=0;CHECK(!Encode(c,rr,b));rr=r;rr.requestHi=rr.requestLo=0;CHECK(!Encode(c,rr,b));
 mmo::client::PartyRewardFeedback model;using R=mmo::client::PartyRewardFeedback::Result;
 CHECK(Encode(c,r,b));CHECK(model.Accept(1,c,b.data(),40,out)==R::StaleSession);CHECK(model.Reset(1));CHECK(!model.Reset(1));
 CHECK(model.Accept(1,c,b.data(),40,out)==R::Show);CHECK(model.Accept(1,c,b.data(),40,out)==R::StaleSequence);
 r.sequence=2;CHECK(Encode(c,r,b));CHECK(model.Accept(1,c,b.data(),40,out)==R::Duplicate);CHECK(out.sequence==0&&model.Watermark()==2);
 for(uint64_t i=3;i<600;++i){r.sequence=i;r.requestHi=55;r.requestLo=i;r.experience=0;r.gold=0;CHECK(Encode(c,r,b));CHECK(model.Accept(1,c,b.data(),40,out)==R::Quiet);CHECK(out.experience==0&&out.gold==0);}
 CHECK(model.RetainedCount()==256);CHECK(model.Reset(2));CHECK(model.RetainedCount()==0);CHECK(model.Accept(1,c,b.data(),40,out)==R::StaleSession);
 r.sequence=UINT64_MAX;CHECK(Encode(c,r,b));CHECK(model.Accept(2,c,b.data(),40,out)==R::Quiet);r.sequence=1;CHECK(Encode(c,r,b));CHECK(model.Accept(2,c,b.data(),40,out)==R::StaleSequence);
 CHECK(!model.Reset(0));std::printf("party feedback: %u checks, %u failures\n",checks,failed);return failed?1:0;
}
