#include <cstddef>
#include "../src/crowd_memory.hpp"
#include <cstdio>
#include <cstdlib>
using namespace adlss;
#define CK(x) do{ if(!(x)){printf("FAIL %d %s\n",__LINE__,#x);bad++;} }while(0)
int main(){int bad=0;
 std::vector<uint8_t> trait(0x260),sub(0x40),man(0x1a0),frag(0x4130+8); std::vector<uint64_t> arr(8);
 float v[4][4]={{0,2000,4000,15000},{0,1500,3000,10000},{0,1500,3000,10000},{0,1000,2000,10000}}; int c[4][4]={{15,25,500,0},{15,20,500,0},{10,15,500,0},{10,10,500,0}};
 auto*t=(crowd_lod_params*)&trait[0xA8]; for(int i=0;i<4;i++){t[i]={{0,500,550,2500},{},10};memcpy(t[i].visible,v[i],16);memcpy(t[i].max_count,c[i],16);t[i].rest[0]=0xdead;}
 auto P=[](void*p){return (uint64_t)p;}; uint64_t ty=0x1234;
 *(uint64_t*)&sub[0x38]=P(man.data());*(uint64_t*)&man[0x190]=P(arr.data());*(int*)&man[0x198]=3;arr[0]=0;arr[2]=8;arr[4]=P(frag.data());
 *(uint64_t*)&frag[0]=ty; uint8_t*F=&frag[8]; memcpy(F,t,0x120);*(int*)(F+0x4120)=0; memcpy(F+0x140,v[0],16);
 auto*cin=(crowd_lod_params*)&trait[0x1C8];*cin=t[1];cin->max_count[1]=30;auto*k=(crowd_calculator*)(F+0x2120);auto setk=[&]{memset(k,0,sizeof(*k));memcpy(k->base,cin->base,16);memcpy(k->visible,cin->visible,16);memcpy(k->max_count,cin->max_count,16);k->max_count[3]=0x7fffffff;for(int i=0;i<3;i++)k->visible_step[i]=(k->visible[i+1]-k->visible[i])*0.004f;k->largest=k->visible[3];};setk();
 int writes=0; crowd_memory m{[](uint64_t a,void*d,size_t n){if(a<4096)return false;memcpy(d,(void*)a,n);return true;},[&](uint64_t a,const void*d,size_t n){memcpy((void*)a,d,n);writes++;return true;}};
 crowd_request r;r.trait=P(trait.data());r.subsystems={16,P(sub.data())};r.fragment_struct=ty;r.distance=8000;r.count=60;
 auto x=crowd_apply(r,m);CK(x.written==1&&x.problem.empty());auto*fs=(crowd_lod_params*)F;CK(fs[2].visible[2]==8000&&fs[2].max_count[1]==60&&fs[2].visible[1]==2000&&fs[2].max_count[0]==15&&fs[2].rest[0]==0xdead);CK(!memcmp(&fs[0],&t[0],0x90)&&!memcmp(&fs[3],&t[3],0x48));
 r.distance=12000;r.count=90;x=crowd_apply(r,m);CK(x.written==1&&fs[2].visible[2]==12000);
 *(int*)(F+0x4120)=2;memcpy(F+0x140,fs[2].visible,16);x=crowd_apply(r,m);CK(x.written==0&&!x.problem.empty());puts(x.problem.c_str());
 *(int*)(F+0x4120)=0;x=crowd_apply(r,m);CK(x.written==0);puts(x.problem.c_str()); // live distances don't match
 memcpy(F+0x140,v[0],16);r.distance=0;r.count=0;x=crowd_apply(r,m);CK(x.written==1&&!memcmp(F,t,0x120));
 CK(x.cinematic_state=="the game's own again");{crowd_calculator a=*k;setk();CK(!memcmp(&a,k,sizeof(a)));}
 r.distance=8000;r.count=60;x=crowd_apply(r,m);CK(x.cinematic_state=="changed too"&&k->visible[2]==8000&&k->visible[3]==10000&&k->max_count[1]==60&&k->visible_step[2]>7.99f&&k->visible_step[2]<8.01f&&k->visible_step[1]>25.99f&&k->visible_step[1]<26.01f);
 r.distance=12000;r.count=90;x=crowd_apply(r,m);CK(x.cinematic_state=="changed too"&&k->visible[2]==12000&&k->visible[3]==13000&&k->largest==13000);
 r.distance=6000;x=crowd_apply(r,m);CK(k->visible[2]==6000&&k->visible[3]==10000&&k->largest==10000);
 k->base[1]=7;{crowd_calculator a=*k;x=crowd_apply(r,m);CK(x.written==1&&!memcmp(&a,k,sizeof(a)));puts(x.cinematic_state.c_str());}setk();
 r.distance=0;x=crowd_apply(r,m);CK(x.cinematic_state=="the game's own");
 r.distance=20000;r.count=60;x=crowd_apply(r,m);CK(x.written==0);puts(x.problem.c_str());
 r.distance=8000;fs[3].visible[1]=1;x=crowd_apply(r,m);CK(x.written==0);fs[3].visible[1]=1000;
 r.fragment_struct=0;x=crowd_apply(r,m);CK(x.written==1);r.fragment_struct=99;x=crowd_apply(r,m);CK(x.written==0);
 t[0].visible[2]=1;x=crowd_apply(r,m);CK(x.written==0);puts(x.problem.c_str());r.trait=16;x=crowd_apply(r,m);CK(x.written==0);puts(x.problem.c_str());
 puts(bad?"BAD":"ALL OK");return bad;}
