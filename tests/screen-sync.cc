// Host-side regression tests for the Android display peer across Surface
// replacement and the bounded no-Surface fallback.
#define sendmsg screen_test_sendmsg
#define shutdown screen_test_shutdown
#define __errno screen_test_errno
#define eventfd screen_test_eventfd
#include "../native/screen.cc"

struct Sent {
    u32 type,n;
    u64 seq;
    size_t bytes;
};
static Sent sent[8];
static int sent_n,shutdowns,test_errno;
static void(*complete_cb)(void*,Stats*);
static void*complete_arg;
static bool transactions_ready;
static int applies;
static float frame_rates[8];
static int frame_rate_n;

extern "C" int pthread_join(long,void**);

extern "C" ssize_t screen_test_sendmsg(int,const msghdr*h,int){
    if(!h||h->iovlen!=1||sent_n==8)return -1;
    Sent&s=sent[sent_n++];
    s.bytes=h->iov[0].n;
    s.type=s.seq=s.n=0;
    if(s.bytes>=D_HEAD){
        DMsg m={};
        memcpy(&m,h->iov[0].b,s.bytes<sizeof m?s.bytes:sizeof m);
        s.type=m.type; s.n=m.n; s.seq=m.seq;
    }
    return (ssize_t)s.bytes;
}
extern "C" int screen_test_shutdown(int,int){ shutdowns++; return 0; }
extern "C" int*screen_test_errno(){ return &test_errno; }
extern "C" int screen_test_eventfd(u32,int){ return -1; }

extern "C" int __android_log_print(int,const char*,const char*,...){ return 0; }
extern "C" {
Tx*ASurfaceTransaction_create(){ return transactions_ready?(Tx*)1:nullptr; }
void ASurfaceTransaction_delete(Tx*){}
void ASurfaceTransaction_apply(Tx*){ applies++; }
void ASurfaceTransaction_setCrop(Tx*,SC*,const ARect&){}
void ASurfaceTransaction_setVisibility(Tx*,SC*,signed char){}
void ASurfaceTransaction_setDesiredPresentTime(Tx*,long){}
void ASurfaceTransaction_setZOrder(Tx*,SC*,int){}
void ASurfaceTransaction_setGeometry(Tx*,SC*,const ARect&,const ARect&,int){}
void ASurfaceTransaction_setBuffer(Tx*,SC*,AHB*,int){}
void ASurfaceTransaction_setBufferAlpha(Tx*,SC*,float){}
void ASurfaceTransaction_setBufferTransparency(Tx*,SC*,signed char){}
void ASurfaceTransaction_setColor(Tx*,SC*,float,float,float,float,int){}
void ASurfaceTransaction_setOnComplete(Tx*,void*arg,void(*cb)(void*,Stats*)){ complete_arg=arg; complete_cb=cb; }
void ASurfaceTransaction_setFrameRate(Tx*,SC*,float rate,signed char){ if(frame_rate_n<8)frame_rates[frame_rate_n++]=rate; }
void ASurfaceTransaction_reparent(Tx*,SC*,SC*){}
void ASurfaceControl_acquire(SC*){}
void ASurfaceControl_release(SC*){}
void AHardwareBuffer_describe(const AHB*,AHBDesc*){}
void AHardwareBuffer_release(AHB*){}
int AHardwareBuffer_lock(AHB*,u64,int,const ARect*,void**){ return -1; }
int AHardwareBuffer_unlock(AHB*,int*){ return 0; }
void ASurfaceTransactionStats_getASurfaceControls(Stats*,SC***controls,size_t*n){
    if(controls)*controls=nullptr;
    if(n)*n=0;
}
void ASurfaceTransactionStats_releaseASurfaceControls(SC**){}
int ASurfaceTransactionStats_getPreviousReleaseFenceFd(Stats*,SC*){ return -1; }
}

static int fail(const char*what){
    static const char*names[]={
        "?", "D_ALLOC", "D_FREE", "D_DISPLAY", "D_SHOW", "D_HELLO",
        "D_VSYNC", "D_DONE", "D_AUDIO", "D_VIDEO", "D_POWER", "D_CAMERA",
        "D_MIC", "D_PLAIN", "D_VIBRATOR", "D_LIGHT", "D_SENSOR", "D_WIFI",
        "D_RELEASE_FAILED"
    };
    const char*type=sent_n&&sent[0].type<sizeof names/sizeof*names
        ?names[sent[0].type]:"unknown";
    write(2,what,strlen(what));
    write(2,": reply=",8);
    write(2,type,strlen(type));
    write(2,"\n",1);
    return 1;
}

static void wait_us(u64 us){
    while(us){
        u32 part=us>1000000?1000000:(u32)us;
        if(usleep(part))break;
        us-=part;
    }
}

static void*new_surface(void*arg){
    wait_us((u64)arg);
    sl.lock();
    root=(SC*)1; for(auto&s:sc)s=(SC*)2; visible=true;
    sl.unlock();
    return nullptr;
}

static void reset_messages(){
    sent_n=shutdowns=applies=frame_rate_n=0; complete_cb=nullptr; complete_arg=nullptr;
}

int main(){
    static_assert(D_DISPLAY_SURFACE_GRACE_NS==10000000000ull);
    static_assert(D_DISPLAY_RELEASE_TIMEOUT_SECONDS==15);
    if(surface_grace_ns!=D_DISPLAY_SURFACE_GRACE_NS)
        return fail("native Surface grace does not use the shared constant");
    W=640; H=480; HZ=60; DPI=160;
    viewport.fit(W,H,W,H,0);

    // If no Surface comes back in time, release the guest so background work
    // does not block, and drop later frames without another grace period.
    surface_grace_ns=0; transactions_ready=false;
    visible=false; root=nullptr;
    DisplayLink link=display_open(7,true);
    int fds[1]={-1};
    for(u64 seq=1;seq<=2;seq++){
        DMsg m={};
        m.type=D_SHOW; m.n=1; m.seq=seq; m.l[0].fence=-1;
        show(link,m,D_HEAD+sizeof(DLayer),fds,0);
        if(sent_n!=(int)seq||sent[seq-1].type!=D_DONE||sent[seq-1].seq!=seq||shutdowns||!surface_stalled)
            return fail("temporary missing Surface broke synchronous display");
    }

    // A replacement Surface 5.614s after the frame must still receive the
    // original producer-owned frame. D_DONE waits until that transaction
    // completes.
    reset_messages();
    DisplayLink next=display_open(8,true); reset_messages();
    // A stalled connection must not suppress the grace period of the next
    // display session, and a returning Surface must clear the state itself.
    surface_grace_ns=D_DISPLAY_SURFACE_GRACE_NS; surface_stalled=true; surface_stalled_epoch=link.epoch; transactions_ready=true;
    visible=false; root=nullptr;
    long thread;
    if(pthread_create(&thread,nullptr,new_surface,(void*)5614000ull))return fail("could not create Surface replacement thread");
    DMsg m={};
    m.type=D_SHOW; m.n=1; m.seq=1; m.l[0].fence=-1; m.l[0].dst[2]=W; m.l[0].dst[3]=H; m.l[0].flags=1; m.l[0].alpha=1; m.l[0].color=0xffffff;
    show(next,m,D_HEAD+sizeof(DLayer),fds,0);
    if(pthread_join(thread,nullptr))return fail("could not join Surface replacement thread");
    if(applies!=1||sent_n||!complete_cb||pending_release!=1||shutdowns||surface_stalled)
        return fail("replacement Surface did not hold the synchronous frame");
    complete_cb(complete_arg,(Stats*)1);
    if(sent_n!=1||sent[0].type!=D_DONE||sent[0].seq!=1||shutdowns)
        return fail("replacement Surface did not release the synchronous frame");

    // Synchronous display is capped at 60 Hz, including fractional cadences
    // from 90 Hz. The guest advertises the same rate it receives in beats.
    const struct { int source,requested,want; bool sync; } rates[]={
        {120,120,60,true},{90,90,60,true},{60,60,60,true},
        {120,120,120,false},{90,90,90,false},{60,60,60,false}
    };
    for(const auto&r:rates){
        if(refresh_hz(r.requested,r.sync)!=r.want)
            return fail("negotiated D_HELLO rate did not match the display mode");
    }
    for(const auto&r:rates){
        u64 credit=0;
        int emitted=0;
        for(int i=0;i<r.source;i++)if(emit_beat((u32)r.source,(u32)r.want,credit))emitted++;
        if(emitted!=r.want)return fail("refresh beat cadence did not preserve its negotiated rate");
    }
    u64 credit=0; int emitted=0;
    for(int i=0;i<120;i++)if(emit_beat(120,30,credit))emitted++;
    if(emitted!=30)return fail("hidden startup beats no longer preserve 30 Hz");
    const struct { int requested,want; bool sync; } hints[]={
        {120,60,true},{90,60,true},{60,60,true},{120,120,false},{90,90,false}
    };
    for(int i=0;i<D_MAXL;i++){ shown[i]=false; sc[i]=nullptr; }
    sc[0]=(SC*)2;
    for(const auto&h:hints){
        DLayer d={}; d.dst[2]=W; d.dst[3]=H; d.flags=1; d.alpha=1; d.color=0xffffff;
        shown[0]=false; frame_hint[0]=0; frame_rate_n=0; pace=h.requested;
        if(!layer(nullptr,0,d,nullptr,h.sync)||frame_rate_n!=1||frame_rates[0]!=(float)h.want)
            return fail("Surface frame-rate hint did not match the negotiated display rate");
    }
    DLayer d={}; d.dst[2]=W; d.dst[3]=H; d.flags=1; d.alpha=1; d.color=0xffffff;
    frame_rate_n=0; shown[0]=true; frame_hint[0]=120; pace=120;
    if(!layer(nullptr,0,d,nullptr,true)||frame_rate_n!=1||frame_rates[0]!=60)
        return fail("Surface frame-rate hint did not update when the synchronous link opened");
    now_n=1; now_l[0]=d; root=(SC*)1; sc[0]=(SC*)2;
    shown[0]=false; frame_hint[0]=0; frame_rate_n=0; applies=0; pace=120;
    again();
    if(applies!=1||frame_rate_n!=1||frame_rates[0]!=60)
        return fail("restored Surface frame-rate hint did not follow the current display link");
    return 0;
}
