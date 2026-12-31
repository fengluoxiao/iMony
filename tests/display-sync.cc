// Host-side protocol test: the guest must not report release before the Android peer acknowledges it.
#include "display/composer.cc"
#include <assert.h>

extern "C" int HiLogPrint(int,int,unsigned,const char*,const char*,...){ return 0; }

enum Scenario { DONE, DELAYED, FAILED, WRONG_SEQ, DISCONNECTED, SILENT, OLD_PEER };
struct Peer { int s; Scenario mode; bool committed,callback; };

static void wait_us(u64 us){
  while(us){
    u32 part=us>1000000?1000000:(u32)us;
    assert(!usleep(part));
    us-=part;
  }
}

static void vblank(u32,u64 t,void*arg){
  if(t!=1)return;
  auto& p=*(Peer*)arg;
  __atomic_store_n(&p.callback,true,__ATOMIC_RELEASE);
  Vec<u32> ids={}; Vec<int> fds={}; assert(GetDisplayReleaseFence(0,ids,fds)==OK);
}

static void*host(void*arg){
  auto& p=*(Peer*)arg;
  DMsg m={};
  assert(d_recv(p.s,m,nullptr)&&m.type==D_DISPLAY&&m.n==D_DISPLAY_SYNC_RELEASE);
  m.type=D_HELLO; m.n=p.mode==OLD_PEER?0:D_DISPLAY_SYNC_RELEASE; m.w=640; m.h=480; m.hz=60; m.dpi=160;
  assert(d_send(p.s,m,D_HEAD,nullptr,0));
  if(p.mode==OLD_PEER)return nullptr;
  assert(d_recv(p.s,m,nullptr)&&m.type==D_SHOW&&m.seq==1&&m.n==1);
  if(p.mode==DONE||p.mode==DELAYED){
    m.type=D_VSYNC; assert(d_send(p.s,m,D_HEAD,nullptr,0));
    for(int i=0;i<200&&!__atomic_load_n(&p.callback,__ATOMIC_ACQUIRE);i++)usleep(1000);
    assert(__atomic_load_n(&p.callback,__ATOMIC_ACQUIRE));
  }
  wait_us(p.mode==DELAYED?5614000:30000);
  assert(!__atomic_load_n(&p.committed,__ATOMIC_ACQUIRE));
  if(p.mode==SILENT)return nullptr;
  if(p.mode==DISCONNECTED){ shutdown(p.s,SHUT_RDWR); return nullptr; }
  m.type=p.mode==FAILED?D_RELEASE_FAILED:D_DONE;
  if(p.mode==WRONG_SEQ)m.seq++;
  assert(d_send(p.s,m,D_HEAD,nullptr,0));
  return nullptr;
}

int main(int argc,char**argv){
  alarm(25);
  assert(argc==2);
  const char* names[]={"done","delayed","failed","wrong-seq","disconnected","silent","old-peer"};
  int index=0; while(index<7&&strcmp(argv[1],names[index]))index++;
  assert(index<7);
  int pair[2]; assert(!socketpair(AF_UNIX,SOCK_SEQPACKET,0,pair)); X.s=pair[0];
  Peer peer={pair[1],(Scenario)index,false,false}; pthread_t p;
  assert(!pthread_create(&p,nullptr,host,&peer));
  pthread_mutex_lock(&M); bool registered=register_display(true); pthread_mutex_unlock(&M);
  assert(registered==(peer.mode!=OLD_PEER));
  if(registered){
    BufferHandle buffer={}; buffer.fd=open("/dev/null",O_RDONLY|O_CLOEXEC); assert(buffer.fd>=0);
    buffer.width=SW; buffer.height=SH; buffer.format=12; assert(SetDisplayClientBuffer(0,buffer,-1)==OK);
    assert(RegDisplayVBlankCallback(0,vblank,&peer)==OK&&SetDisplayVsyncEnabled(0,true)==OK);
    timespec before={}; if(peer.mode==SILENT)assert(!clock_gettime(CLOCK_MONOTONIC,&before));
    int fence=-2; int r=Commit(0,fence); __atomic_store_n(&peer.committed,true,__ATOMIC_RELEASE);
    if(peer.mode==SILENT){
      timespec after={}; assert(!clock_gettime(CLOCK_MONOTONIC,&after));
      u64 elapsed=(u64)(after.tv_sec-before.tv_sec)*1000000000ull;
      elapsed=after.tv_nsec>=before.tv_nsec?elapsed+(u64)(after.tv_nsec-before.tv_nsec):elapsed-(u64)(before.tv_nsec-after.tv_nsec);
      assert(elapsed>=14000000000ull);
    }
    assert(r==((peer.mode==DONE||peer.mode==DELAYED)?OK:FAIL)&&fence==-1);
    Vec<u32> ids={}; Vec<int> fds={}; assert(GetDisplayReleaseFence(0,ids,fds)==r);
    close(buffer.fd);
  }
  assert(!pthread_join(p,nullptr));
  return 0;
}
