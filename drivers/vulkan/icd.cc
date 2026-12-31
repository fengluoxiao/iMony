// The front of the phone's Vulkan driver. All work is done by Mesa, which drives the phone's GPU directly, in the process that draws: Turnip (vulkan.tu.so) an Adreno, PanVK (vulkan.mali.so) a Mali, or Venus (vulkan.venus.so) through Virtio DRM.
// This file adds what HarmonyOS expects beside it: VK_OHOS_native_buffer and VK_OHOS_external_memory, turned into Linux dma-bufs and sync files.
#define VK_NO_PROTOTYPES
#define VK_ENABLE_BETA_EXTENSIONS
#define VK_USE_PLATFORM_OHOS
#include <vulkan/vulkan.h>
#include <vulkan/vk_icd.h>
#include <drm/drm_fourcc.h>
#include <linux/dma-buf.h>
#include <pthread.h>
#include "link.h"
#include "virtio.h"
extern "C" int HiLogPrint(int type,int level,unsigned domain,const char*tag,const char*fmt,...);
#define LOG(l,...) HiLogPrint(3,l,0xD001400,"mshvk",__VA_ARGS__)
enum { ST_NATIVE_BUFFER=1000453001, ST_SWAPCHAIN_IMAGE=1000453002 }; // VK_OHOS_native_buffer is not in the public headers
struct VkNativeBufferOHOS { VkStructureType sType; const void*pNext; BufferHandle*handle; };
#define API static VKAPI_ATTR
static PFN_vkGetInstanceProcAddr tu_gipa; static PFN_GetPhysicalDeviceProcAddr tu_gpdpa; static PFN_vkGetDeviceProcAddr tu_gdpa; static VkInstance inst; static VkDevice dev0; static bool hps,order_access;
static bool mali,virtio; static void*driver; static u32 import_memory_types;
static bool load(){ static bool ok=[]{
  int k=open("/dev/kgsl-3d0",O_RDWR|O_CLOEXEC),m=-1; if(k>=0)close(k); else { m=open("/dev/mali0",O_RDWR|O_CLOEXEC); if(m>=0)close(m); }
  mali=m>=0; virtio=k<0&&!mali&&virtio_render_node();
  const char*path=k>=0?"/vendor/lib64/passthrough/vulkan.tu.so":mali?"/vendor/lib64/passthrough/vulkan.mali.so":virtio?venus_icd:nullptr;
  if(!path){ LOG(6,"no supported GPU device node; Virtio DRM: %{public}s",strerror(errno)); return false; }
  LOG(4,"using Vulkan backend %{public}s",path);
  driver=dlopen(path,RTLD_NOW|RTLD_LOCAL); if(!driver){ LOG(6,"no driver %{public}s: %{public}s",path,dlerror()); return false; }
  tu_gipa=(PFN_vkGetInstanceProcAddr)dlsym(driver,"vk_icdGetInstanceProcAddr"); tu_gpdpa=(PFN_GetPhysicalDeviceProcAddr)dlsym(driver,"vk_icdGetPhysicalDeviceProcAddr");
  if(!tu_gipa){ LOG(6,"driver %{public}s has no vk_icdGetInstanceProcAddr",path); dlclose(driver); return false; }
  auto neg=(PFN_vkNegotiateLoaderICDInterfaceVersion)dlsym(driver,"vk_icdNegotiateLoaderICDInterfaceVersion"); u32 v=5;
  if(neg&&neg(&v)!=VK_SUCCESS){ LOG(6,"driver %{public}s rejected ICD interface negotiation",path); dlclose(driver); return false; }
  if(!tu_gpdpa)tu_gpdpa=(PFN_GetPhysicalDeviceProcAddr)tu_gipa(nullptr,"vk_icdGetPhysicalDeviceProcAddr");
  return true;
}(); return ok; }
#define I(n) ((PFN_##n)(tu_gipa?tu_gipa(inst,#n):nullptr))                                      // the driver's own function
static PFN_vkVoidFunction device_proc(VkDevice d,const char*n){ auto get=__atomic_load_n(&tu_gdpa,__ATOMIC_ACQUIRE); return get&&d?get(d,n):nullptr; }
#define D(n) ([]{ static PFN_##n f; auto p=__atomic_load_n(&f,__ATOMIC_ACQUIRE); if(!p){ p=(PFN_##n)device_proc(__atomic_load_n(&dev0,__ATOMIC_ACQUIRE),#n); if(p)__atomic_store_n(&f,p,__ATOMIC_RELEASE); } return p; }())
static const VkBaseInStructure*find(const void*p,int t){ for(auto*s=(const VkBaseInStructure*)p;s;s=s->pNext)if((int)s->sType==t)return s; return nullptr; }
// a chain without what only HarmonyOS knows. The structures belong to the caller, so the links are put back afterwards
struct Without { struct { VkBaseInStructure*at; const VkBaseInStructure*was; } u[16]; int n=0; const void*head; Without(const void*p,bool shadow_memory=false){ head=p; VkBaseInStructure*prev=nullptr; for(auto*s=(VkBaseInStructure*)p;s;s=(VkBaseInStructure*)s->pNext){ int t=(int)s->sType; bool ours=t==ST_NATIVE_BUFFER||t==ST_SWAPCHAIN_IMAGE||(t>=1000452000&&t<1000453000)||t==VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO||t==VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_OHOS||t==VK_STRUCTURE_TYPE_IMPORT_NATIVE_BUFFER_INFO_OHOS||t==VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO||t==VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT||(shadow_memory&&(t==VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO||t==VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR)); if(!ours){ prev=s; continue; } if(!prev)head=s->pNext; else if(n<16){ u[n++]={prev,prev->pNext}; prev->pNext=s->pNext; } } } ~Without(){ while(n)n--,u[n].at->pNext=u[n].was; } };
// ---- what has to be remembered about a picture ----
struct ExtPlane { u64 offset; u32 pitch,rows,bytes; };
struct Shadow {
  VkDeviceMemory mem; void*map; VkDeviceSize mapSize;
  int fd; void*ext; VkDeviceSize extSize;
  dev_t bufferDevice; ino_t bufferInode;
  int width,height,stride,format; u64 usage;
  int planes; ExtPlane ep[2]; u64 ioff[2],ipitch[2];
  VkImage image; bool owned,live,pending; int refs; Shadow*next;
};
struct Pic { u64 h; int fmt; VkDeviceMemory own; Shadow*sh; Pic*next; }; static Pic*pics[1024]; static Lock pl; static u32 slot(u64 h){ return (h>>4^h>>14)&1023; }
static void pic_add(u64 h,int fmt,VkDeviceMemory own,Shadow*sh=nullptr){ pl.lock(); for(Pic*p=pics[slot(h)];p;p=p->next)if(p->h==h){ if(fmt)p->fmt=fmt; if(own)p->own=own; if(sh)p->sh=sh; pl.unlock(); return; } Pic*p=(Pic*)calloc(1,sizeof(Pic)); p->h=h; p->fmt=fmt; p->own=own; p->sh=sh; p->next=pics[slot(h)]; pics[slot(h)]=p; pl.unlock(); }
static bool pic_get(u64 h,Pic*o,bool take=false){ pl.lock(); for(Pic**p=&pics[slot(h)];*p;p=&(*p)->next)if((*p)->h==h){ Pic*q=*p; *o=*q; if(take){ *p=q->next; free(q); } pl.unlock(); return true; } pl.unlock(); return false; }
static Shadow*shadows[1024]; static Lock shl; static int nshadow;
static void shadow_add(Shadow*s){ if(!s)return; s->refs=1; s->live=true; shl.lock(); s->next=shadows[slot((u64)s->mem)]; shadows[slot((u64)s->mem)]=s; __atomic_add_fetch(&nshadow,1,__ATOMIC_RELEASE); shl.unlock(); }
static Shadow*shadow_get(VkDeviceMemory m,bool take=false){ if(!m)return nullptr; shl.lock(); for(Shadow**p=&shadows[slot((u64)m)];*p;p=&(*p)->next)if((*p)->mem==m){ Shadow*s=*p; if(take){ *p=s->next; __atomic_sub_fetch(&nshadow,1,__ATOMIC_RELEASE); } else __atomic_add_fetch(&s->refs,1,__ATOMIC_ACQ_REL); shl.unlock(); return s; } shl.unlock(); return nullptr; }
static VkFormat vkfmt(int f){ switch(f){ case 3:return VK_FORMAT_R5G6B5_UNORM_PACK16; case 11:case 12:return VK_FORMAT_R8G8B8A8_UNORM; case 13:return VK_FORMAT_R8G8B8_UNORM; case 19:case 20:return VK_FORMAT_B8G8R8A8_UNORM; case 34:return VK_FORMAT_A2B10G10R10_UNORM_PACK32; case 39:return VK_FORMAT_R16G16B16A16_SFLOAT; case 24:case 25:return VK_FORMAT_G8_B8R8_2PLANE_420_UNORM; case 35:case 36:return VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16; } return VK_FORMAT_UNDEFINED; }
static u32 pixel(VkFormat f){ switch((int)f){ case VK_FORMAT_R8_UNORM:return 1; case VK_FORMAT_R5G6B5_UNORM_PACK16:case VK_FORMAT_R8G8_UNORM:return 2; case VK_FORMAT_R8G8B8_UNORM:return 3; case VK_FORMAT_R16G16B16A16_SFLOAT:case VK_FORMAT_R16G16B16A16_UNORM:return 8; } return 4; }
static int ext_of(const void*p){ auto*e=(const VkExternalFormatOHOS*)find(p,VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_OHOS); return e?(int)e->externalFormat:0; }
typedef BufferHandle*(*gethandle_t)(const void*); static BufferHandle*handle_of(const void*b){ static gethandle_t f; if(!f){ f=(gethandle_t)dlsym(RTLD_DEFAULT,"OH_NativeBuffer_GetBufferHandle"); if(!f){ static const char*const libs[]={"libnative_buffer.z.so","libnative_buffer.so","libsurface.z.so"}; for(auto*n:libs)if(void*l=dlopen(n,RTLD_NOW)){ f=(gethandle_t)dlsym(l,"OH_NativeBuffer_GetBufferHandle"); if(f)break; } } } return f?f(b):nullptr; }
// ---- memory: a HarmonyOS buffer is a dma-buf ----
static VkResult fd_types(VkDevice d,int fd,u32*out){ *out=0; VkMemoryFdPropertiesKHR p={VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR,nullptr,0}; auto f=D(vkGetMemoryFdPropertiesKHR); if(!f)return VK_ERROR_FEATURE_NOT_PRESENT; VkResult r=f(d,VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,fd,&p); if(!r)*out=p.memoryTypeBits; return r; }
static bool native_buffer_size(const BufferHandle*h,VkDeviceSize*out,bool*used_size=nullptr){
  if(used_size)*used_size=false;
  if(!h||h->fd<0||!out)return false;
  errno=0; off_t n=lseek(h->fd,0,SEEK_END);
  if(n>0){ *out=(VkDeviceSize)n; return true; }
  if(h->size>0){ *out=(VkDeviceSize)h->size; if(used_size)*used_size=true; return true; }
  return false;
}
static bool import_type_eligible(const VkMemoryType &t){
  return !(t.propertyFlags&(VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT|VK_MEMORY_PROPERTY_PROTECTED_BIT));
}
// Venus cannot attach an externally imported dma-buf resource to its host
// context. Expose only device-local, host-visible types accepted by the
// native-buffer caller; the bridge maps a normal Venus allocation as shadow.
static u32 query_import_types(VkPhysicalDevice p){
  auto get=I(vkGetPhysicalDeviceMemoryProperties); if(!get)return 0;
  VkPhysicalDeviceMemoryProperties m={}; get(p,&m);
  const u32 n=m.memoryTypeCount;
  if(!n||n>32)return 0;
  u32 bits=0;
  for(u32 i=0;i<n;i++){
    const VkMemoryPropertyFlags flags=m.memoryTypes[i].propertyFlags;
    if(import_type_eligible(m.memoryTypes[i])&&
       (flags&(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))==
         (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))bits|=1u<<i;
  }
  return bits;
}
static u32 venus_import_types(){
  u32 bits=__atomic_load_n(&import_memory_types,__ATOMIC_ACQUIRE);
  if(bits)return bits;
  VkPhysicalDevice p=VK_NULL_HANDLE; u32 n=1; VkResult r=VK_ERROR_INITIALIZATION_FAILED;
  auto enumerate=I(vkEnumeratePhysicalDevices);
  if(enumerate)r=enumerate(inst,&n,&p);
  if((r==VK_SUCCESS||r==VK_INCOMPLETE)&&n&&p)bits=query_import_types(p);
  if(bits)__atomic_store_n(&import_memory_types,bits,__ATOMIC_RELEASE);
  return bits;
}
static void bad_native_buffer(const char*stage,const OH_NativeBuffer*b,const BufferHandle*h,long long result,int error,u32*calls){
  if(__atomic_fetch_add(calls,1,__ATOMIC_RELAXED)>=8)return;
  dprintf(2,"msh-vk native %s failed: object=%llu handle=%llu result=%lld errno=%d fd=%d %dx%d stride=%d format=%d size=%d usage=%llu\n",
    stage,(unsigned long long)(u64)b,(unsigned long long)(u64)h,result,error,h?h->fd:-1,h?h->width:0,h?h->height:0,h?h->stride:0,h?h->format:0,h?h->size:0,(unsigned long long)(h?h->usage:0));
}
static bool plane_span_ok(u64 offset,u32 pitch,u32 rows,u32 bytes,VkDeviceSize size){
  if(!pitch||!rows||!bytes||bytes>pitch||offset>size)return false;
  return (u64)(rows-1)*pitch+bytes<=size-offset;
}
static bool shadow_planes(Shadow*s){
  const u32 w=(u32)s->width,h=(u32)s->height,pitch=(u32)s->stride;
  if(!w||!h||!pitch)return false;
  const int f=s->format;
  if(f==24||f==25||f==35||f==36){
    const u32 yh=(h+1)&~1u,bytes=f==35||f==36?2u:1u;
    s->planes=2;
    s->ep[0]={0,pitch,h,w*bytes};
    s->ep[1]={(u64)pitch*yh,pitch,yh/2,((w+1)&~1u)*bytes};
  }else{
    VkFormat vf=vkfmt(f);
    if(vf==VK_FORMAT_UNDEFINED)return false;
    s->planes=1;
    s->ep[0]={0,pitch,h,w*pixel(vf)};
  }
  for(int i=0;i<s->planes;i++)if(!plane_span_ok(s->ep[i].offset,s->ep[i].pitch,s->ep[i].rows,s->ep[i].bytes,s->extSize))return false;
  return true;
}
static void shadow_release(Shadow*s){
  if(!s||__atomic_sub_fetch(&s->refs,1,__ATOMIC_ACQ_REL))return;
  if(s->ext)munmap(s->ext,(size_t)s->extSize);
  if(s->fd>=0)close(s->fd);
  free(s);
}
static void shadow_unmap(VkDevice d,Shadow*s){
  if(!s||!s->map)return;
  auto unmap=D(vkUnmapMemory); if(unmap)unmap(d,s->mem);
  s->map=nullptr;
}
static VkResult shadow_alloc(VkDevice d,const BufferHandle*h,const VkMemoryAllocateInfo*requested,
                             const VkAllocationCallbacks*c,VkDeviceMemory*out,Shadow**outs,bool owned){
  static u32 bad_alloc; VkDeviceSize native=0;
  if(!h||h->fd<0||!native_buffer_size(h,&native)){ bad_native_buffer("shadow-size",nullptr,h,0,errno,&bad_alloc); return VK_ERROR_INVALID_EXTERNAL_HANDLE; }
  u32 bits=venus_import_types();
  if(!bits)return VK_ERROR_FEATURE_NOT_PRESENT;
  VkDeviceSize size=native;
  if(requested&&requested->allocationSize>size)size=requested->allocationSize;
  if(requested)if(auto*di=(const VkMemoryDedicatedAllocateInfo*)find(requested->pNext,VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO))if(di->image){
    auto req=D(vkGetImageMemoryRequirements); if(!req)return VK_ERROR_INITIALIZATION_FAILED;
    VkMemoryRequirements need={}; req(d,di->image,&need);
    bits&=need.memoryTypeBits;
    if(!bits){
      LOG(6,"Venus native shadow: image has no host-visible memory type (%{public}#x)",need.memoryTypeBits);
      return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    if(size<need.size)size=need.size;
    const VkDeviceSize align=need.alignment?need.alignment:1;
    if(size>~(VkDeviceSize)0-(align-1))return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    size=(size+align-1)&~(align-1);
  }
  const u32 requested_type=requested?requested->memoryTypeIndex:32;
  const u32 type=requested_type<32&&(bits&(1u<<requested_type))?requested_type:(u32)__builtin_ctz(bits);
  if(size>(VkDeviceSize)(size_t)-1||native>(VkDeviceSize)(size_t)-1)return VK_ERROR_OUT_OF_HOST_MEMORY;
  VkMemoryAllocateInfo a=requested?*requested:VkMemoryAllocateInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,nullptr,size,type};
  a.allocationSize=size; a.memoryTypeIndex=type;
  auto alloc=D(vkAllocateMemory); if(!alloc)return VK_ERROR_INITIALIZATION_FAILED;
  VkDeviceMemory mem=VK_NULL_HANDLE; VkResult r=alloc(d,&a,c,&mem);
  if(r){ LOG(6,"Venus native shadow allocation of %{public}llu bytes: %{public}d",(unsigned long long)size,r); return r; }
  auto map=D(vkMapMemory); void*shadow=nullptr;
  if(!map)r=VK_ERROR_FEATURE_NOT_PRESENT;
  else r=map(d,mem,0,size,0,&shadow);
  if(r){ D(vkFreeMemory)(d,mem,c); return r; }
  int fd; do fd=fcntl(h->fd,F_DUPFD_CLOEXEC,0); while(fd<0&&errno==EINTR);
  if(fd<0){ D(vkUnmapMemory)(d,mem); D(vkFreeMemory)(d,mem,c); return VK_ERROR_TOO_MANY_OBJECTS; }
  struct stat st={};
  if(fstat(fd,&st)){ close(fd); D(vkUnmapMemory)(d,mem); D(vkFreeMemory)(d,mem,c); return VK_ERROR_INVALID_EXTERNAL_HANDLE; }
  void*ext=mmap(nullptr,(size_t)native,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
  if(ext==MAP_FAILED){
    const int why=errno; close(fd); D(vkUnmapMemory)(d,mem); D(vkFreeMemory)(d,mem,c);
    if(__atomic_fetch_add(&bad_alloc,1,__ATOMIC_RELAXED)<8)LOG(6,"Venus native shadow cannot map fd %{public}d: %{public}s",h->fd,strerror(why));
    return VK_ERROR_INVALID_EXTERNAL_HANDLE;
  }
  auto*s=(Shadow*)calloc(1,sizeof(Shadow)); if(!s){ munmap(ext,(size_t)native); close(fd); D(vkUnmapMemory)(d,mem); D(vkFreeMemory)(d,mem,c); return VK_ERROR_OUT_OF_HOST_MEMORY; }
  s->mem=mem; s->map=shadow; s->mapSize=size; s->fd=fd; s->ext=ext; s->extSize=native;
  s->bufferDevice=st.st_dev; s->bufferInode=st.st_ino;
  s->width=h->width; s->height=h->height; s->stride=h->stride; s->format=h->format; s->usage=h->usage; s->owned=owned;
  if(!shadow_planes(s)){
    if(__atomic_fetch_add(&bad_alloc,1,__ATOMIC_RELAXED)<8)LOG(6,"Venus native shadow unsupported layout: fd=%{public}d %{public}dx%{public}d stride=%{public}d format=%{public}d size=%{public}d",h->fd,h->width,h->height,h->stride,h->format,h->size);
    D(vkUnmapMemory)(d,mem); D(vkFreeMemory)(d,mem,c);
    munmap(ext,(size_t)native); close(fd); free(s); return VK_ERROR_FORMAT_NOT_SUPPORTED;
  }
  *out=mem; *outs=s; return VK_SUCCESS;
}
static void shadow_dma_sync(int fd,u64 flags){
  dma_buf_sync q={flags}; int r; do r=ioctl(fd,DMA_BUF_IOCTL_SYNC,&q); while(r<0&&errno==EINTR);
  if(r<0&&errno!=ENOTTY&&errno!=EINVAL){ static u32 said; if(__atomic_fetch_add(&said,1,__ATOMIC_RELAXED)<4)LOG(5,"Venus native dma-buf cache sync: %{public}s",strerror(errno)); }
}
static VkResult shadow_copy(Shadow*s,bool upload){
  if(!s||!s->live||!s->map||!s->ext||s->planes<1)return VK_ERROR_INITIALIZATION_FAILED;
  if(!upload){
    auto invalidate=D(vkInvalidateMappedMemoryRanges); if(!invalidate)return VK_ERROR_FEATURE_NOT_PRESENT;
    VkMappedMemoryRange r={VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,nullptr,s->mem,0,VK_WHOLE_SIZE};
    VkResult vr=invalidate(__atomic_load_n(&dev0,__ATOMIC_ACQUIRE),1,&r); if(vr)return vr;
  }
  shadow_dma_sync(s->fd,DMA_BUF_SYNC_START|(upload?DMA_BUF_SYNC_READ:DMA_BUF_SYNC_WRITE));
  for(int i=0;i<s->planes;i++){
    const ExtPlane&e=s->ep[i];
    u8*sp=(u8*)s->map+s->ioff[i],*xp=(u8*)s->ext+e.offset;
    u8*dst=upload?sp:xp,*src=upload?xp:sp;
    const u64 dp=upload?s->ipitch[i]:e.pitch,ps=upload?e.pitch:s->ipitch[i];
    for(u32 y=0;y<e.rows;y++)memcpy(dst+(u64)y*dp,src+(u64)y*ps,e.bytes);
  }
  shadow_dma_sync(s->fd,DMA_BUF_SYNC_END|(upload?DMA_BUF_SYNC_READ:DMA_BUF_SYNC_WRITE));
  if(upload){
    auto flush=D(vkFlushMappedMemoryRanges); if(!flush)return VK_ERROR_FEATURE_NOT_PRESENT;
    VkMappedMemoryRange r={VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,nullptr,s->mem,0,VK_WHOLE_SIZE};
    VkResult vr=flush(__atomic_load_n(&dev0,__ATOMIC_ACQUIRE),1,&r); if(vr)return vr;
  }
  return VK_SUCCESS;
}
static Shadow*shadow_image(VkImage image){
  Pic p={}; if(!image||!pic_get((u64)image,&p)||!p.sh)return nullptr;
  __atomic_add_fetch(&p.sh->refs,1,__ATOMIC_ACQ_REL); return p.sh;
}
static VkResult shadow_finish(VkDevice d,VkImage image,Shadow*s){
  auto layout=D(vkGetImageSubresourceLayout); if(!layout)return VK_ERROR_FEATURE_NOT_PRESENT;
  for(int i=0;i<s->planes;i++){
    VkImageSubresource sub={s->planes==1?VK_IMAGE_ASPECT_COLOR_BIT:(i?VK_IMAGE_ASPECT_PLANE_1_BIT:VK_IMAGE_ASPECT_PLANE_0_BIT),0,0};
    VkSubresourceLayout l={}; layout(d,image,&sub,&l);
    if(!plane_span_ok(l.offset,l.rowPitch,s->ep[i].rows,s->ep[i].bytes,s->mapSize)){
      LOG(6,"Venus native shadow layout plane %{public}d: offset=%{public}llu pitch=%{public}llu rows=%{public}u bytes=%{public}u",i,(unsigned long long)l.offset,(unsigned long long)l.rowPitch,s->ep[i].rows,s->ep[i].bytes);
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    s->ioff[i]=l.offset; s->ipitch[i]=l.rowPitch;
  }
  shl.lock(); s->image=image; __atomic_store_n(&s->pending,true,__ATOMIC_RELEASE); shl.unlock();
  __atomic_add_fetch(&s->refs,1,__ATOMIC_ACQ_REL);
  pic_add((u64)image,s->format,s->owned?s->mem:VK_NULL_HANDLE,s);
  return VK_SUCCESS;
}
struct ShadowFence { int fd; ShadowFence*next; };
static ShadowFence*shadow_fences; static Lock fl; static int nfence;
static bool shadow_watch_fd(int fd){
  if(fd<0)return true;
  auto*f=(ShadowFence*)malloc(sizeof(ShadowFence)); if(!f)return false;
  f->fd=fd; fl.lock(); f->next=shadow_fences; shadow_fences=f; __atomic_add_fetch(&nfence,1,__ATOMIC_RELEASE); fl.unlock();
  return true;
}
static bool shadow_wait_fences(){
  if(!__atomic_load_n(&nfence,__ATOMIC_ACQUIRE))return true;
  fl.lock(); ShadowFence*head=shadow_fences; shadow_fences=nullptr; fl.unlock();
  int n=0; for(auto*f=head;f;f=f->next)n++;
  if(!n)return true;
  pollfd*ps=(pollfd*)calloc(n,sizeof(pollfd)); ShadowFence**fs=(ShadowFence**)calloc(n,sizeof(ShadowFence*));
  if(!ps||!fs){ free(ps); free(fs); fl.lock(); while(head){ auto*f=head; head=f->next; f->next=shadow_fences; shadow_fences=f; } fl.unlock(); return false; }
  n=0; for(auto*f=head;f;f=f->next){ fs[n]=f; ps[n]={f->fd,POLLIN,0}; n++; }
  u64 deadline=now()+10000000000ull; int left=n; bool ok=true;
  while(left){
    u64 t=now(); if(t>=deadline){ ok=false; break; }
    int ms=(int)((deadline-t+999999)/1000000),r=poll(ps,n,ms);
    if(r<0&&errno==EINTR)continue;
    if(r<=0){ ok=false; break; }
    for(int i=0;i<n;i++)if(fs[i]&&ps[i].revents){
      const short events=ps[i].revents;
      if((events&POLLIN)&&!(events&(POLLERR|POLLNVAL|POLLHUP))){
        close(fs[i]->fd); free(fs[i]); fs[i]=nullptr; ps[i].fd=-1; left--; __atomic_sub_fetch(&nfence,1,__ATOMIC_RELEASE);
      }else{
        ok=false; close(fs[i]->fd); free(fs[i]); fs[i]=nullptr; ps[i].fd=-1; left--; __atomic_sub_fetch(&nfence,1,__ATOMIC_RELEASE);
      }
    }
    if(!ok)break;
  }
  if(left){ fl.lock(); for(int i=0;i<n;i++)if(fs[i]){ fs[i]->next=shadow_fences; shadow_fences=fs[i]; } fl.unlock(); }
  free(ps); free(fs);
  if(!ok){ static u32 said; if(__atomic_fetch_add(&said,1,__ATOMIC_RELAXED)<4)LOG(6,"Venus native acquire fence wait timed out or failed"); }
  return ok;
}
static bool shadow_wait_fd(int fd,u64 timeout=10000000000ull){
  if(fd==-1)return true;
  if(fd<0)return false;
  pollfd p={fd,POLLIN,0}; u64 deadline=now()+timeout; int r=0;
  for(;;){ u64 t=now(); if(t>=deadline){ r=0; break; } r=poll(&p,1,(int)((deadline-t+999999)/1000000)); if(r>=0||errno!=EINTR)break; r=0; }
  return r>0&&(p.revents&POLLIN)&&!(p.revents&(POLLERR|POLLNVAL|POLLHUP));
}
static Lock submit_lock;
static VkDeviceSize shadow_refresh_buffer(const BufferHandle*h){
  if(!__atomic_load_n(&nshadow,__ATOMIC_ACQUIRE))return 0;
  struct stat st={}; if(fstat(h->fd,&st))return 0;
  VkDeviceSize size=0;
  // RenderService queries properties again when drawing a cached image. The fd
  // number can differ, but the imported dma-buf and its layout stay the same.
  submit_lock.lock(); shl.lock();
  for(auto*s:shadows)for(;s;s=s->next){
    if(!s->image||s->owned||s->bufferDevice!=st.st_dev||s->bufferInode!=st.st_ino||
       s->width!=h->width||s->height!=h->height||s->stride!=h->stride||s->format!=h->format)continue;
    __atomic_store_n(&s->pending,true,__ATOMIC_RELEASE);
    if(s->mapSize>size)size=s->mapSize;
  }
  shl.unlock(); submit_lock.unlock();
  return size;
}
static VkResult shadow_track_acquire(VkImage image,int*watch){
  submit_lock.lock();
  Shadow*s=shadow_image(image);
  if(!s){ if(watch&&*watch>=0){ close(*watch); *watch=-1; } submit_lock.unlock(); return VK_SUCCESS; }
  if(watch&&*watch>=0){
    if(shadow_watch_fd(*watch))*watch=-1;
    else if(!shadow_wait_fd(*watch)){ close(*watch); *watch=-1; shadow_release(s); submit_lock.unlock(); return VK_TIMEOUT; }
    else { close(*watch); *watch=-1; }
  }
  __atomic_store_n(&s->pending,true,__ATOMIC_RELEASE);
  shadow_release(s); submit_lock.unlock(); return VK_SUCCESS;
}
static VkResult shadow_prepare_submit(){
  if(!virtio||!__atomic_load_n(&nshadow,__ATOMIC_ACQUIRE))return VK_SUCCESS;
  submit_lock.lock();
  int count=0; shl.lock(); for(auto*s:shadows)for(;s;s=s->next)if(s->live&&__atomic_load_n(&s->pending,__ATOMIC_ACQUIRE))count++; shl.unlock();
  if(!count){ submit_lock.unlock(); return VK_SUCCESS; }
  if(!shadow_wait_fences()){ submit_lock.unlock(); return VK_TIMEOUT; }
  Shadow*local[16],**list=count<=16?local:(Shadow**)calloc(count,sizeof(Shadow*));
  if(!list){ submit_lock.unlock(); return VK_ERROR_OUT_OF_HOST_MEMORY; }
  int n=0; shl.lock(); for(auto*s:shadows)for(;s;s=s->next)if(s->live&&__atomic_exchange_n(&s->pending,false,__ATOMIC_ACQ_REL)){ if(n<count){ list[n++]=s; __atomic_add_fetch(&s->refs,1,__ATOMIC_ACQ_REL); } else __atomic_store_n(&s->pending,true,__ATOMIC_RELEASE); } shl.unlock();
  if(!n){ submit_lock.unlock(); return VK_SUCCESS; }
  VkResult r=VK_SUCCESS;
  for(int i=0;i<n;i++){
    if(!r)r=shadow_copy(list[i],true);
    if(r)__atomic_store_n(&list[i]->pending,true,__ATOMIC_RELEASE);
  }
  for(int i=0;i<n;i++)shadow_release(list[i]);
  if(list!=local)free(list);
  submit_lock.unlock();
  return r;
}
static VkResult shadow_upload_image(VkImage image){
  Shadow*s=shadow_image(image); if(!s)return VK_SUCCESS;
  submit_lock.lock();
  VkResult r=shadow_copy(s,true);
  if(!r)__atomic_store_n(&s->pending,false,__ATOMIC_RELEASE);
  submit_lock.unlock();
  shadow_release(s); return r;
}
static VkDeviceSize shadow_image_requirement(VkDevice d,const BufferHandle*h){
  if(!h||h->width<=0||h->height<=0)return 0;
  const VkFormat format=vkfmt(h->format);
  if(format==VK_FORMAT_UNDEFINED)return 0;
  const bool yuv=format==VK_FORMAT_G8_B8R8_2PLANE_420_UNORM||
                 format==VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
  const VkImageUsageFlags usages[]={
      static_cast<VkImageUsageFlags>(VK_IMAGE_USAGE_SAMPLED_BIT|(yuv?0u:VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT|
          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)),
      static_cast<VkImageUsageFlags>(VK_IMAGE_USAGE_SAMPLED_BIT|(yuv?0u:VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT)),
      VK_IMAGE_USAGE_SAMPLED_BIT,
      VK_IMAGE_USAGE_TRANSFER_DST_BIT,
  };
  auto create=D(vkCreateImage); auto requirements=D(vkGetImageMemoryRequirements); auto destroy=D(vkDestroyImage);
  if(!create||!requirements||!destroy)return 0;
  VkDeviceSize size=0;
  for(u32 i=0;i<sizeof(usages)/sizeof(usages[0]);i++){
    VkImageCreateInfo ci={VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,nullptr,0,VK_IMAGE_TYPE_2D,format,
        {(u32)h->width,(u32)h->height,1},1,1,VK_SAMPLE_COUNT_1_BIT,VK_IMAGE_TILING_LINEAR,
        usages[i],VK_SHARING_MODE_EXCLUSIVE,0,nullptr,VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage image=VK_NULL_HANDLE; if(create(d,&ci,nullptr,&image))continue;
    VkMemoryRequirements need={}; requirements(d,image,&need); destroy(d,image,nullptr);
    if(i==0)return need.size;
    if(need.size>size)size=need.size;
  }
  return size;
}
static void shadow_device_cleanup(VkDevice d){
  fl.lock(); ShadowFence*f=shadow_fences; shadow_fences=nullptr; __atomic_store_n(&nfence,0,__ATOMIC_RELEASE); fl.unlock();
  while(f){ auto*n=f->next; if(f->fd>=0)close(f->fd); free(f); f=n; }
  for(auto&head:shadows){
    Shadow*s=head; head=nullptr;
    while(s){ auto*n=s->next; shadow_unmap(d,s); s->live=false; s->refs=1; shadow_release(s); s=n; }
  }
  __atomic_store_n(&nshadow,0,__ATOMIC_RELEASE);
  pl.lock();
  for(auto&head:pics){ Pic*p=head; head=nullptr; while(p){ auto*n=p->next; free(p); p=n; } }
  pl.unlock();
}
API VkResult x_vkGetMemoryFdPropertiesKHR(VkDevice d,VkExternalMemoryHandleTypeFlagBits type,int fd,VkMemoryFdPropertiesKHR*p){
  if(!p)return VK_ERROR_INITIALIZATION_FAILED;
  p->memoryTypeBits=0;
  auto native=D(vkGetMemoryFdPropertiesKHR);
  if(!virtio||d!=__atomic_load_n(&dev0,__ATOMIC_ACQUIRE)||type!=VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT)
    return native?native(d,type,fd,p):VK_ERROR_FEATURE_NOT_PRESENT;
  if(fd<0||fcntl(fd,F_GETFD)<0)return VK_ERROR_INVALID_EXTERNAL_HANDLE;
  u32 bits=venus_import_types();
  if(!bits)return native?native(d,type,fd,p):VK_ERROR_FEATURE_NOT_PRESENT;
  p->memoryTypeBits=bits;
  static u32 said; if(__atomic_fetch_add(&said,1,__ATOMIC_RELAXED)<4)dprintf(2,"msh-vk Venus dma-buf properties: fd=%d types=0x%x\n",fd,bits);
  return VK_SUCCESS;
}
// Buffers for the screen are marked for the Mali driver (drivers/mali/mali.patch): the display reads memory only, so what the GPU draws into them must not stay in caches it shares with the CPU
static const VkBaseInStructure for_screen={(VkStructureType)1000999001,nullptr};
static VkResult import(VkDevice d,const BufferHandle*h,const void*next,VkDeviceMemory*o,
                       const VkMemoryAllocateInfo*requested=nullptr,const VkAllocationCallbacks*allocator=nullptr){
  static u32 bad_import; if(!h||h->fd<0){ bad_native_buffer("import-fd",nullptr,h,0,errno,&bad_import); return VK_ERROR_INVALID_EXTERNAL_HANDLE; }
  auto alloc=D(vkAllocateMemory); if(!alloc)return VK_ERROR_INITIALIZATION_FAILED;
  VkDeviceSize size=0; bool used_size=false; errno=0;
  if(!native_buffer_size(h,&size,&used_size)){ bad_native_buffer("import-size",nullptr,h,0,errno,&bad_import); return VK_ERROR_INVALID_EXTERNAL_HANDLE; }
  if(used_size){ static u32 fallbacks; if(__atomic_fetch_add(&fallbacks,1,__ATOMIC_RELAXED)<4)dprintf(2,"msh-vk dma-buf size fallback: fd=%d size=%llu\n",h->fd,(unsigned long long)size); }
  u32 bits=0;
  if(virtio)bits=venus_import_types();
  if(!bits){ VkResult tr=fd_types(d,h->fd,&bits); if(tr){ bad_native_buffer("import-types",nullptr,h,tr,errno,&bad_import); return VK_ERROR_INVALID_EXTERNAL_HANDLE; } }
  if(requested&&requested->allocationSize){ if(requested->allocationSize>size)return VK_ERROR_INVALID_EXTERNAL_HANDLE; size=requested->allocationSize; }
  if(virtio)if(auto*di=(const VkMemoryDedicatedAllocateInfo*)find(next,VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO))if(di->image){
    auto req=D(vkGetImageMemoryRequirements); if(!req)return VK_ERROR_INITIALIZATION_FAILED;
    VkMemoryRequirements need={}; req(d,di->image,&need);
    if(size<need.size){ LOG(6,"Venus dma-buf: %{public}llu bytes, image requires %{public}llu",(unsigned long long)size,(unsigned long long)need.size); return VK_ERROR_INVALID_EXTERNAL_HANDLE; }
    bits&=need.memoryTypeBits;
  }
  if(!bits){ bad_native_buffer("import-bits",nullptr,h,0,0,&bad_import); return VK_ERROR_INVALID_EXTERNAL_HANDLE; }
  u32 type=requested?requested->memoryTypeIndex:(u32)__builtin_ctz(bits);
  if(type>=32||!(bits&(1u<<type)))return VK_ERROR_INVALID_EXTERNAL_HANDLE;
  int fd; do fd=fcntl(h->fd,F_DUPFD_CLOEXEC,0); while(fd<0&&errno==EINTR);
  if(fd<0)return errno==EMFILE||errno==ENFILE?VK_ERROR_TOO_MANY_OBJECTS:VK_ERROR_INVALID_EXTERNAL_HANDLE;
  VkBaseInStructure mark=for_screen;
  if(mali&&d_screen((u32)h->format,h->usage)){ mark.pNext=(const VkBaseInStructure*)next; next=&mark; }
  VkImportMemoryFdInfoKHR im={VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,next,VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,fd};
  VkMemoryAllocateInfo a={VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,&im,size,type};
  VkResult r=alloc(d,&a,allocator,o);
  if(r){ close(fd); LOG(6,"import of %{public}llu bytes: %{public}d",(unsigned long long)size,r); }
  return r;
}
static VkResult import_image(VkDevice d,const BufferHandle*h,VkImage image,VkDeviceMemory*o){
  // Venus forwards the renderer's DEDICATED_ONLY bit. The private swapchain
  // import owns the entire allocation and binds it to this image at offset 0.
  VkMemoryDedicatedAllocateInfo dedicated={VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,nullptr,image,VK_NULL_HANDLE};
  return import(d,h,virtio?&dedicated:nullptr,o);
}
API VkResult x_vkAllocateMemory(VkDevice d,const VkMemoryAllocateInfo*a,const VkAllocationCallbacks*c,VkDeviceMemory*o){
  if(auto*ex=(const VkExportMemoryAllocateInfo*)find(a->pNext,VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO))
    if(ex->handleTypes&VK_EXTERNAL_MEMORY_HANDLE_TYPE_OH_NATIVE_BUFFER_BIT_OHOS)return VK_ERROR_INVALID_EXTERNAL_HANDLE;
  if(auto*im=(const VkImportNativeBufferInfoOHOS*)find(a->pNext,VK_STRUCTURE_TYPE_IMPORT_NATIVE_BUFFER_INFO_OHOS)){
    const BufferHandle*h=handle_of(im->buffer);
    if(virtio){
      Without w(a->pNext,true); VkMemoryAllocateInfo k=*a; k.pNext=w.head;
      VkDeviceMemory m=VK_NULL_HANDLE; Shadow*s=nullptr; VkResult r=shadow_alloc(d,h,&k,c,&m,&s,false);
      if(!r){ shadow_add(s); *o=m; }
      return r;
    }
    Without w(a->pNext); return import(d,h,w.head,o,a,c);
  }
  Without w(a->pNext); VkMemoryAllocateInfo k=*a; k.pNext=w.head;
  auto alloc=D(vkAllocateMemory); return alloc?alloc(d,&k,c,o):VK_ERROR_INITIALIZATION_FAILED;
}
API void x_vkFreeMemory(VkDevice d,VkDeviceMemory m,const VkAllocationCallbacks*c){
  Shadow*s=nullptr;
  if(virtio){
    submit_lock.lock(); s=shadow_get(m,true);
    if(s){ shadow_unmap(d,s); s->live=false; s->image=VK_NULL_HANDLE; }
    submit_lock.unlock();
  }
  auto free_memory=D(vkFreeMemory); if(free_memory)free_memory(d,m,c);
  if(s)shadow_release(s);
}
// ---- pictures ----
// A picture for a HarmonyOS buffer that is only named when the memory comes: its rows are those of the buffer this thread asked about just before
static __thread struct { int w,h,fmt; u32 stride; } asked;
API VkResult x_vkCreateImage(VkDevice d,const VkImageCreateInfo*ci,const VkAllocationCallbacks*c,VkImage*o){ auto*nb=(const VkNativeBufferOHOS*)find(ci->pNext,ST_NATIVE_BUFFER); auto*ex=(const VkExternalMemoryImageCreateInfo*)find(ci->pNext,VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO); int ext=ext_of(ci->pNext); bool shared=nb||ext||(ex&&(ex->handleTypes&VK_EXTERNAL_MEMORY_HANDLE_TYPE_OH_NATIVE_BUFFER_BIT_OHOS))||find(ci->pNext,ST_SWAPCHAIN_IMAGE); if(!shared)return D(vkCreateImage)(d,ci,c,o);
  const BufferHandle*h=nb?nb->handle:nullptr; VkImageCreateInfo k=*ci; int fmt=h?h->format:ext; if(k.format==VK_FORMAT_UNDEFINED)k.format=vkfmt(fmt); bool yuv=k.format==VK_FORMAT_G8_B8R8_2PLANE_420_UNORM||k.format==VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
  u32 px=yuv?(k.format==VK_FORMAT_G8_B8R8_2PLANE_420_UNORM?1:2):pixel(k.format); u64 st=h?(u64)h->stride:yuv?(k.extent.width*px+255)&~255ull:asked.w==(int)k.extent.width&&asked.h==(int)k.extent.height&&asked.stride>=k.extent.width*px?asked.stride:d_row(k.extent.width*px,px); VkSubresourceLayout pls[2]; memset(pls,0,sizeof pls); pls[0].rowPitch=pls[1].rowPitch=st; pls[1].offset=st*((k.extent.height+1)&~1u); // as drivers/display/gralloc.cc lays them out
  Without w(ci->pNext); VkImageDrmFormatModifierExplicitCreateInfoEXT m={VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,w.head,0,yuv?2u:1u,pls}; VkResult r;
  if(virtio){
    k.pNext=w.head; k.tiling=VK_IMAGE_TILING_LINEAR; r=D(vkCreateImage)(d,&k,c,o);
  }else{
    VkExternalMemoryImageCreateInfo e={VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,&m,VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT}; k.pNext=&e; k.tiling=VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT; r=D(vkCreateImage)(d,&k,c,o);
  }
  if(r){ LOG(6,"picture %{public}ux%{public}u format %{public}d: %{public}d",k.extent.width,k.extent.height,k.format,r); return r; }
  if(virtio){
    if(h){
      VkMemoryDedicatedAllocateInfo dedicated={VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,nullptr,*o,VK_NULL_HANDLE};
      VkMemoryAllocateInfo a={VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,&dedicated,0,0};
      VkDeviceMemory own=VK_NULL_HANDLE; Shadow*s=nullptr; r=shadow_alloc(d,h,&a,nullptr,&own,&s,true);
      if(!r){ shadow_add(s); r=D(vkBindImageMemory)(d,*o,own,0); if(!r)r=shadow_finish(d,*o,s); }
      if(r){ D(vkDestroyImage)(d,*o,c); if(own)x_vkFreeMemory(d,own,nullptr); else if(s)shadow_release(s); return r; }
    }else pic_add((u64)*o,fmt,VK_NULL_HANDLE);
    return VK_SUCCESS;
  }
  VkDeviceMemory own=VK_NULL_HANDLE; if(h){ r=import_image(d,h,*o,&own); if(!r)r=D(vkBindImageMemory)(d,*o,own,0); if(r){ D(vkDestroyImage)(d,*o,c); if(own)D(vkFreeMemory)(d,own,nullptr); return r; } } pic_add((u64)*o,fmt,own); return VK_SUCCESS; }
API void x_vkDestroyImage(VkDevice d,VkImage i,const VkAllocationCallbacks*c){ Pic p={}; bool k=i&&pic_get((u64)i,&p,true); D(vkDestroyImage)(d,i,c); if(k&&p.sh)shadow_release(p.sh); if(k&&p.own)x_vkFreeMemory(d,p.own,nullptr); }
API VkResult x_vkBindImageMemory(VkDevice d,VkImage image,VkDeviceMemory memory,VkDeviceSize offset){ Shadow*s=virtio?shadow_get(memory):nullptr; VkResult r=D(vkBindImageMemory)(d,image,memory,offset); if(!r&&s)r=shadow_finish(d,image,s); if(s)shadow_release(s); return r; }
API VkResult x_vkBindImageMemory2(VkDevice d,u32 n,const VkBindImageMemoryInfo*b){
  for(u32 i=0;i<n;i++){
    auto*nb=(const VkNativeBufferOHOS*)find(b[i].pNext,ST_NATIVE_BUFFER);
    Pic p={};
    if(nb&&nb->handle){
      if(pic_get((u64)b[i].image,&p)&&(p.own||p.sh))continue;
      if(virtio){
        Shadow*s=shadow_get(b[i].memory);
        if(!s)return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        Without w(b[i].pNext); VkBindImageMemoryInfo k=b[i]; k.pNext=w.head;
        auto bind=D(vkBindImageMemory2); if(!bind)bind=(PFN_vkBindImageMemory2)D(vkBindImageMemory2KHR);
        VkResult r=bind?bind(d,1,&k):VK_ERROR_FEATURE_NOT_PRESENT;
        if(!r)r=shadow_finish(d,b[i].image,s);
        shadow_release(s);
        if(r)return r;
        continue;
      }
      VkDeviceMemory m=VK_NULL_HANDLE; VkResult r=import_image(d,nb->handle,b[i].image,&m);
      if(r)return r;
      r=D(vkBindImageMemory)(d,b[i].image,m,0);
      if(r){ D(vkFreeMemory)(d,m,nullptr); return r; }
      pic_get((u64)b[i].image,&p,true); pic_add((u64)b[i].image,p.fmt?p.fmt:nb->handle->format,m);
      continue;
    }
    if(!b[i].memory)continue;
    Shadow*s=virtio?shadow_get(b[i].memory):nullptr;
    auto bind=D(vkBindImageMemory2); if(!bind)bind=(PFN_vkBindImageMemory2)D(vkBindImageMemory2KHR);
    if(!bind){ if(s)shadow_release(s); return VK_ERROR_FEATURE_NOT_PRESENT; }
    VkResult r=bind(d,1,b+i);
    if(!r&&s)r=shadow_finish(d,b[i].image,s);
    if(s)shadow_release(s);
    if(r)return r;
  }
  return VK_SUCCESS;
}
API VkResult x_vkCreateImageView(VkDevice d,const VkImageViewCreateInfo*c,const VkAllocationCallbacks*a,VkImageView*o){ VkImageViewCreateInfo v=*c; Pic p={}; if(v.format==VK_FORMAT_UNDEFINED&&pic_get((u64)v.image,&p))v.format=vkfmt(p.fmt); return D(vkCreateImageView)(d,&v,a,o); }
// 25 and 36 are HarmonyOS' formats with red-difference first (NV21, what cameras give); Vulkan only knows the other order, so the two are exchanged here
API VkResult x_vkCreateSamplerYcbcrConversion(VkDevice d,const VkSamplerYcbcrConversionCreateInfo*c,const VkAllocationCallbacks*a,VkSamplerYcbcrConversion*o){ VkSamplerYcbcrConversionCreateInfo v=*c; int e=ext_of(c->pNext); Without w(c->pNext); if(v.format==VK_FORMAT_UNDEFINED)v.format=vkfmt(e?e:24); if(e==25||e==36){ v.components.r=VK_COMPONENT_SWIZZLE_B; v.components.b=VK_COMPONENT_SWIZZLE_R; } v.pNext=w.head; auto create=D(vkCreateSamplerYcbcrConversion); if(!create)create=(PFN_vkCreateSamplerYcbcrConversion)D(vkCreateSamplerYcbcrConversionKHR); return create?create(d,&v,a,o):VK_ERROR_FEATURE_NOT_PRESENT; }
API VkResult x_vkGetPhysicalDeviceImageFormatProperties2(VkPhysicalDevice p,const VkPhysicalDeviceImageFormatInfo2*i,VkImageFormatProperties2*o){
  auto query=I(vkGetPhysicalDeviceImageFormatProperties2); if(!query)query=(PFN_vkGetPhysicalDeviceImageFormatProperties2)I(vkGetPhysicalDeviceImageFormatProperties2KHR); if(!query)return VK_ERROR_FEATURE_NOT_PRESENT;
  auto*e=(const VkPhysicalDeviceExternalImageFormatInfo*)find(i->pNext,VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO);
  bool ohos=e&&e->handleType==VK_EXTERNAL_MEMORY_HANDLE_TYPE_OH_NATIVE_BUFFER_BIT_OHOS;
  if(!ohos)return query(p,i,o);
  VkPhysicalDeviceImageFormatInfo2 k=*i; int ext=ext_of(i->pNext); if(k.format==VK_FORMAT_UNDEFINED)k.format=vkfmt(ext);
  VkImageFormatProperties2 queried={VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,nullptr,{}};
  if(virtio){
    Without w(i->pNext); k.pNext=w.head; k.tiling=VK_IMAGE_TILING_LINEAR;
    VkResult r=query(p,&k,&queried); if(r)return r;
    o->imageFormatProperties=queried.imageFormatProperties;
    if(auto*x=(VkExternalImageFormatProperties*)find(o->pNext,VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES))
      x->externalMemoryProperties={VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT,0,e->handleType};
  }else{
    k.tiling=VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    VkExternalImageFormatProperties props={VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,nullptr,{}};
    VkPhysicalDeviceImageFormatInfo2 query_info=k;
    VkPhysicalDeviceExternalImageFormatInfo dma={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,nullptr,VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkPhysicalDeviceImageDrmFormatModifierInfoEXT mod={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,&dma,DRM_FORMAT_MOD_LINEAR,VK_SHARING_MODE_EXCLUSIVE,0,nullptr};
    query_info.pNext=&mod; queried.pNext=&props;
    VkResult r=query(p,&query_info,&queried); if(r)return r;
    if(!(props.externalMemoryProperties.externalMemoryFeatures&VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT))return VK_ERROR_FORMAT_NOT_SUPPORTED;
    o->imageFormatProperties=queried.imageFormatProperties;
    if(auto*x=(VkExternalImageFormatProperties*)find(o->pNext,VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES))
      x->externalMemoryProperties={props.externalMemoryProperties.externalMemoryFeatures&~VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT,0,e->handleType};
  }
  if(auto*u=(VkNativeBufferUsageOHOS*)find(o->pNext,VK_STRUCTURE_TYPE_NATIVE_BUFFER_USAGE_OHOS))u->OHOSNativeBufferUsage=0x300;
  return VK_SUCCESS;
}
// ---- HarmonyOS' own entries ----
API VkResult x_vkGetNativeBufferPropertiesOHOS(VkDevice d,const OH_NativeBuffer*b,VkNativeBufferPropertiesOHOS*o){
  asked={}; static u32 no_handle,no_fd,bad_seek,bad_types;
  if(!b||!o)return VK_ERROR_INITIALIZATION_FAILED;
  errno=0; BufferHandle*h=handle_of(b); int err=errno;
  if(!h){ bad_native_buffer("get-handle",b,h,0,err,&no_handle); return VK_ERROR_INVALID_EXTERNAL_HANDLE; }
  if(h->fd<0){ bad_native_buffer("fd",b,h,0,0,&no_fd); return VK_ERROR_INVALID_EXTERNAL_HANDLE; }
  VkDeviceSize native=0; bool used_size=false;
  if(!native_buffer_size(h,&native,&used_size)){ bad_native_buffer("lseek",b,h,0,errno,&bad_seek); return VK_ERROR_INVALID_EXTERNAL_HANDLE; }
  o->allocationSize=native;
  if(used_size){ static u32 fallbacks; if(__atomic_fetch_add(&fallbacks,1,__ATOMIC_RELAXED)<4)dprintf(2,"msh-vk native buffer size fallback: fd=%d size=%d errno=%d\n",h->fd,h->size,errno); }
  u32 types=virtio?venus_import_types():0; VkResult r=VK_SUCCESS;
  if(!types)r=fd_types(d,h->fd,&types);
  if(r||!types){ bad_native_buffer("memory-types",b,h,r,errno,&bad_types); return VK_ERROR_INVALID_EXTERNAL_HANDLE; }
  if(virtio){
    VkDeviceSize need=shadow_refresh_buffer(h);
    if(!need)need=shadow_image_requirement(d,h);
    if(need>o->allocationSize)o->allocationSize=need;
  }
  o->memoryTypeBits=types;
  if(virtio){ static u32 said; if(__atomic_fetch_add(&said,1,__ATOMIC_RELAXED)<8)dprintf(2,"msh-vk Venus native buffer: fd=%d size=%llu types=0x%x format=%d %dx%d stride=%d\n",h->fd,(unsigned long long)o->allocationSize,types,h->format,h->width,h->height,h->stride); }
  if(h->stride>0)asked={h->width,h->height,h->format,(u32)h->stride};
  if(auto*f=(VkNativeBufferFormatPropertiesOHOS*)find(o->pNext,VK_STRUCTURE_TYPE_NATIVE_BUFFER_FORMAT_PROPERTIES_OHOS)){
    int m=h->format; bool yuv=m==24||m==25||m==35||m==36;
    f->format=yuv?VK_FORMAT_UNDEFINED:vkfmt(m); f->externalFormat=f->format==VK_FORMAT_UNDEFINED?(u64)m:0;
    f->formatFeatures=VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT|VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT|VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT|VK_FORMAT_FEATURE_BLIT_SRC_BIT|VK_FORMAT_FEATURE_BLIT_DST_BIT|VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT|VK_FORMAT_FEATURE_TRANSFER_SRC_BIT|VK_FORMAT_FEATURE_TRANSFER_DST_BIT|(yuv?VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT|VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT:0);
    f->samplerYcbcrConversionComponents={};
    f->suggestedYcbcrModel=yuv?VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709:VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY;
    f->suggestedYcbcrRange=yuv?VK_SAMPLER_YCBCR_RANGE_ITU_NARROW:VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    f->suggestedXChromaOffset=f->suggestedYChromaOffset=yuv?VK_CHROMA_LOCATION_MIDPOINT:VK_CHROMA_LOCATION_COSITED_EVEN;
  }
  return VK_SUCCESS;
}
API VkResult x_vkGetMemoryNativeBufferOHOS(VkDevice,const VkMemoryGetNativeBufferInfoOHOS*,OH_NativeBuffer**o){
  if(o)*o=nullptr;
  // Keep the extension ABI for RenderService's import path, but do not claim
  // that this driver can construct native buffers for arbitrary Vulkan memory.
  if(virtio){ static unsigned calls; if(__atomic_fetch_add(&calls,1,__ATOMIC_RELAXED)==0)LOG(5,"OHOS native buffer export is unavailable"); }
  return VK_ERROR_UNKNOWN;
}
API VkResult x_vkGetSwapchainGrallocUsageOHOS(VkDevice,VkFormat,VkImageUsageFlags,u64*u){ *u=0x100|0x200|8; return VK_SUCCESS; }
// OHOS Flutter's Impeller swapchain (KHRSwapchainImplVK) acquires an image with render_ready,
// waits on render_ready once for an image write barrier, then waits on render_ready a second time
// in Present()'s layout-transition vkQueueSubmit (1 command buffer) on the same queue without re-signaling it.
// Track only semaphores temporarily imported by vkAcquireImageOHOS and forgive at most one duplicate wait on the same queue.
struct AcqSem { VkSemaphore s; VkQueue q; int st; u64 gen; }; // 0: unused, 1: acquired, 2: consumed once on q
static AcqSem acqs[64]; static u32 acq_at; static int nacq; static u64 acq_gen; static Lock acql;
static void acq_set(VkSemaphore s){ if(!s)return; acql.lock(); AcqSem*z=nullptr,*old=nullptr; for(auto&e:acqs){ if(e.st&&e.s==s){ e.q=VK_NULL_HANDLE; e.st=1; e.gen=++acq_gen; acql.unlock(); return; } if(!e.st&&!z)z=&e; else if(e.st==2&&!old)old=&e; } AcqSem*e=z?z:old?old:&acqs[acq_at++&63]; if(!e->st)__atomic_add_fetch(&nacq,1,__ATOMIC_ACQ_REL); *e={s,VK_NULL_HANDLE,1,++acq_gen}; acql.unlock(); }
static void acq_clear(VkSemaphore s){ if(!s||!__atomic_load_n(&nacq,__ATOMIC_ACQUIRE))return; acql.lock(); for(auto&e:acqs)if(e.st&&e.s==s){ e={}; __atomic_sub_fetch(&nacq,1,__ATOMIC_ACQ_REL); break; } acql.unlock(); }
static void acq_snap(AcqSem out[64]){ acql.lock(); memcpy(out,acqs,sizeof acqs); acql.unlock(); }
static bool acq_sim_wait(AcqSem snap[64],u64&dirty,VkSemaphore s,VkQueue q){ if(!s)return false; for(int i=0;i<64;i++)if(snap[i].st&&snap[i].s==s){ dirty|=1ull<<i; if(snap[i].st==1){ snap[i].st=2; snap[i].q=q; return false; } bool same=snap[i].st==2&&snap[i].q==q; snap[i].st=0; return same; } return false; }
static void acq_sim_clear(AcqSem snap[64],u64&dirty,VkSemaphore s){ if(!s)return; for(int i=0;i<64;i++)if(snap[i].st&&snap[i].s==s){ snap[i].st=0; dirty|=1ull<<i; return; } }
static void acq_commit(const AcqSem snap[64],u64 dirty){ if(!dirty)return; acql.lock(); for(int i=0;i<64;i++)if(dirty>>i&1){ auto&cur=acqs[i]; if(cur.st&&cur.s==snap[i].s&&cur.gen==snap[i].gen){ if(!snap[i].st){ cur={}; __atomic_sub_fetch(&nacq,1,__ATOMIC_ACQ_REL); } else { cur.st=snap[i].st; cur.q=snap[i].q; cur.gen=++acq_gen; } } } acql.unlock(); }
static void acq_log_drop(){ static u32 dropped; u32 c=__atomic_add_fetch(&dropped,1,__ATOMIC_RELAXED); if(c<=3)LOG(5,"dropping duplicate wait on swapchain acquire semaphore (count=%{public}u)",c); }
static size_t submit_pnext_size(VkStructureType t){ switch((int)t){ case VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO: return sizeof(VkTimelineSemaphoreSubmitInfo); case VK_STRUCTURE_TYPE_DEVICE_GROUP_SUBMIT_INFO: return sizeof(VkDeviceGroupSubmitInfo); case VK_STRUCTURE_TYPE_PROTECTED_SUBMIT_INFO: return sizeof(VkProtectedSubmitInfo); case VK_STRUCTURE_TYPE_PERFORMANCE_QUERY_SUBMIT_INFO_KHR: return sizeof(VkPerformanceQuerySubmitInfoKHR); case VK_STRUCTURE_TYPE_FRAME_BOUNDARY_EXT: return sizeof(VkFrameBoundaryEXT); default: return 0; } }
static bool submit_pnext_wait_ext(const VkBaseInStructure*s){ if((int)s->sType==VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO){ auto*t=(const VkTimelineSemaphoreSubmitInfo*)s; return t->waitSemaphoreValueCount&&t->pWaitSemaphoreValues; } if((int)s->sType==VK_STRUCTURE_TYPE_DEVICE_GROUP_SUBMIT_INFO){ auto*g=(const VkDeviceGroupSubmitInfo*)s; return g->waitSemaphoreCount&&g->pWaitSemaphoreDeviceIndices; } return false; }
static bool add_ok(size_t&a,size_t b){ if(b>~(size_t)0-a)return false; a+=b; return true; }
API VkResult x_vkAcquireImageOHOS(VkDevice d,VkImage image,int fd,VkSemaphore s,VkFence f){
  if(fd< -1)return VK_ERROR_INVALID_EXTERNAL_HANDLE;
  if(!s&&!f){
    if(fd<0)return virtio?shadow_upload_image(image):VK_SUCCESS;
    const u64 deadline=now()+3000000000ull; pollfd p={fd,POLLIN,0}; int r=0;
    for(u64 t=now();t<deadline;t=now()){ r=poll(&p,1,(int)((deadline-t+999999)/1000000)); if(r>=0||errno!=EINTR)break; r=0; }
    close(fd);
    if(!r)return VK_TIMEOUT;
    if(!(r>0&&(p.revents&POLLIN)&&!(p.revents&(POLLERR|POLLNVAL|POLLHUP))))return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    return virtio?shadow_upload_image(image):VK_SUCCESS;
  }
  auto semaphore=s?(PFN_vkImportSemaphoreFdKHR)device_proc(d,"vkImportSemaphoreFdKHR"):nullptr;
  auto fence=f?(PFN_vkImportFenceFdKHR)device_proc(d,"vkImportFenceFdKHR"):nullptr;
  if((s&&!semaphore)||(f&&!fence)){ if(fd>=0)close(fd); return VK_ERROR_FEATURE_NOT_PRESENT; }
  int watch=-1;
  if(virtio&&fd>=0){ do watch=fcntl(fd,F_DUPFD_CLOEXEC,0); while(watch<0&&errno==EINTR); if(watch<0){ close(fd); return VK_ERROR_TOO_MANY_OBJECTS; } }
  int g=fd;
  if(s&&f&&fd>=0){
    do g=fcntl(fd,F_DUPFD_CLOEXEC,0); while(g<0&&errno==EINTR);
    // dup failure is not SYNC_FD -1, which would signal the semaphore early.
    if(g<0){ const int why=errno; close(fd); if(watch>=0)close(watch); return why==EMFILE||why==ENFILE?VK_ERROR_TOO_MANY_OBJECTS:VK_ERROR_INVALID_EXTERNAL_HANDLE; }
  }
  if(s){
    VkImportSemaphoreFdInfoKHR i={VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,nullptr,s,VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,g};
    VkResult r=semaphore(d,&i);
    if(r){ if(g>=0)close(g); if(f&&fd>=0)close(fd); if(watch>=0)close(watch); return r; }
    acq_set(s);
  }
  if(f){
    VkImportFenceFdInfoKHR i={VK_STRUCTURE_TYPE_IMPORT_FENCE_FD_INFO_KHR,nullptr,f,VK_FENCE_IMPORT_TEMPORARY_BIT,VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,fd};
    VkResult r=fence(d,&i); if(r){ if(fd>=0)close(fd); if(watch>=0)close(watch); return r; }
  }
  if(virtio){ VkResult r=shadow_track_acquire(image,&watch); if(r)return r; }
  return VK_SUCCESS;
}
API void x_vkDestroySemaphore(VkDevice d,VkSemaphore s,const VkAllocationCallbacks*c){ acq_clear(s); D(vkDestroySemaphore)(d,s,c); }
static bool render_service(){
  static const bool rs=[]{ char b[256]; int f=open("/proc/self/cmdline",O_RDONLY|O_CLOEXEC),n=f<0?0:(int)read(f,b,255); if(f>=0)close(f); b[n>0?n:0]=0; return strstr(b,"render_service")!=nullptr; }();
  return rs;
}
API VkResult x_vkImportSemaphoreFdKHR(VkDevice d,const VkImportSemaphoreFdInfoKHR*i){
  // RenderService uses a GPU semaphore for the producer fence even on cache
  // hits. A CPU shadow copy must see that fence before the next property query.
  if(virtio&&i&&i->handleType==VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT&&
     i->fd>=0&&render_service()&&!shadow_wait_fd(i->fd,3000000000ull))return VK_TIMEOUT;
  VkResult r=D(vkImportSemaphoreFdKHR)(d,i);
  if(r)return r;
  if(i)acq_clear(i->semaphore);
  return VK_SUCCESS;
}
API VkResult x_vkQueueSubmit(VkQueue q,u32 n,const VkSubmitInfo*b,VkFence f){ if(VkResult sr=shadow_prepare_submit())return sr; if(!n||!b||!__atomic_load_n(&nacq,__ATOMIC_ACQUIRE))return D(vkQueueSubmit)(q,n,b,f);
  size_t tw=0,ts=0; for(u32 i=0;i<n;i++){ if(!add_ok(tw,b[i].pWaitSemaphores?b[i].waitSemaphoreCount:0)||!add_ok(ts,b[i].pSignalSemaphores?b[i].signalSemaphoreCount:0))return VK_ERROR_OUT_OF_HOST_MEMORY; }
  if(!tw&&!ts)return D(vkQueueSubmit)(q,n,b,f);
  u8 ds[64]; u8*dr=tw<=64?ds:(u8*)calloc(tw,1); if(!dr)return VK_ERROR_OUT_OF_HOST_MEMORY; bool any=false;
  AcqSem snap[64]; acq_snap(snap); u64 dirty=0;
  size_t o=0; for(u32 i=0;i<n;i++){ u32 wc=b[i].pWaitSemaphores?b[i].waitSemaphoreCount:0; for(u32 j=0;j<wc;j++){ bool d=acq_sim_wait(snap,dirty,b[i].pWaitSemaphores[j],q); dr[o+j]=d; any|=d; } if(b[i].pSignalSemaphores)for(u32 j=0;j<b[i].signalSemaphoreCount;j++)acq_sim_clear(snap,dirty,b[i].pSignalSemaphores[j]); o+=wc; }
  if(!any){ if(dr!=ds)free(dr); VkResult r=D(vkQueueSubmit)(q,n,b,f); if(!r)acq_commit(snap,dirty); return r; }
  // Pre-scan per-batch pNext chains so caller structs are never mutated in place.
  size_t pbytes=0,tvn=0,dgn=0; u8 bks[16]; u8*bk=n<=16?bks:(u8*)calloc(n,1); if(!bk){ if(dr!=ds)free(dr); return VK_ERROR_OUT_OF_HOST_MEMORY; }
  o=0; bool can_drop=false;
  for(u32 i=0;i<n;i++){ u32 cnt=b[i].pWaitSemaphores?b[i].waitSemaphoreCount:0; bool d_i=false; for(u32 j=0;j<cnt;j++)d_i|=dr[o+j]!=0;
    if(d_i){ const VkBaseInStructure*last=nullptr; for(auto*s=(const VkBaseInStructure*)b[i].pNext;s;s=s->pNext)if(submit_pnext_wait_ext(s))last=s;
      bool ok=true; size_t nb=0,nt=0,nd=0;
      if(last)for(auto*s=(const VkBaseInStructure*)b[i].pNext;s;s=s->pNext){ size_t sz=submit_pnext_size(s->sType); if(!sz){ LOG(5,"keeping submit with unknown pNext sType=%{public}d before wait extension",(int)s->sType); ok=false; break; }
        size_t al=(sz+7)&~(size_t)7; if(!add_ok(nb,al)){ ok=false; break; }
        if((int)s->sType==VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO){ auto*t=(const VkTimelineSemaphoreSubmitInfo*)s; if(t->waitSemaphoreValueCount&&t->pWaitSemaphoreValues&&!add_ok(nt,t->waitSemaphoreValueCount<cnt?t->waitSemaphoreValueCount:cnt)){ ok=false; break; } }
        else if((int)s->sType==VK_STRUCTURE_TYPE_DEVICE_GROUP_SUBMIT_INFO){ auto*g=(const VkDeviceGroupSubmitInfo*)s; if(g->waitSemaphoreCount&&g->pWaitSemaphoreDeviceIndices&&!add_ok(nd,g->waitSemaphoreCount<cnt?g->waitSemaphoreCount:cnt)){ ok=false; break; } }
        if(s==last)break; }
      if(ok&&add_ok(pbytes,nb)&&add_ok(tvn,nt)&&add_ok(dgn,nd)){ bk[i]=last?2:1; can_drop=true; } }
    o+=cnt; }
  if(!can_drop){ if(bk!=bks)free(bk); if(dr!=ds)free(dr); VkResult r=D(vkQueueSubmit)(q,n,b,f); if(!r)acq_commit(snap,dirty); return r; }
  acq_log_drop();
  VkSubmitInfo sbs[16]; VkSubmitInfo*sb=n<=16?sbs:(VkSubmitInfo*)calloc(n,sizeof *sb);
  VkSemaphore wss[64]; VkSemaphore*ws=tw<=64?wss:(VkSemaphore*)calloc(tw,sizeof *ws);
  VkPipelineStageFlags sms[64]; VkPipelineStageFlags*sm=tw<=64?sms:(VkPipelineStageFlags*)calloc(tw,sizeof *sm);
  alignas(8) u8 pbs[512]; u8*pb=pbytes<=512?pbs:(u8*)calloc(pbytes,1);
  u64 tvs[64]; u64*tv=tvn<=64?tvs:(u64*)calloc(tvn,sizeof *tv);
  u32 dgs[64]; u32*dg=dgn<=64?dgs:(u32*)calloc(dgn,sizeof *dg);
  if(!sb||!ws||!sm||!pb||!tv||!dg){ if(dg!=dgs)free(dg); if(tv!=tvs)free(tv); if(pb!=pbs)free(pb); if(sm!=sms)free(sm); if(ws!=wss)free(ws); if(sb!=sbs)free(sb); if(bk!=bks)free(bk); if(dr!=ds)free(dr); return VK_ERROR_OUT_OF_HOST_MEMORY; }
  o=0; size_t wo=0,po=0,to=0,go_i=0;
  for(u32 i=0;i<n;i++){ sb[i]=b[i]; u32 cnt=b[i].pWaitSemaphores?b[i].waitSemaphoreCount:0;
    if(bk[i]){ u32 k=0; for(u32 j=0;j<cnt;j++)if(!dr[o+j]){ ws[wo+k]=b[i].pWaitSemaphores[j]; sm[wo+k]=b[i].pWaitDstStageMask?b[i].pWaitDstStageMask[j]:0; k++; }
      sb[i].waitSemaphoreCount=k; sb[i].pWaitSemaphores=k?ws+wo:nullptr; sb[i].pWaitDstStageMask=k&&b[i].pWaitDstStageMask?sm+wo:nullptr;
      if(bk[i]==2){ const VkBaseInStructure*last=nullptr; for(auto*s=(const VkBaseInStructure*)b[i].pNext;s;s=s->pNext)if(submit_pnext_wait_ext(s))last=s;
        VkBaseOutStructure*head=nullptr,*prev=nullptr;
        for(auto*s=(const VkBaseInStructure*)b[i].pNext;s;s=s->pNext){ size_t sz=submit_pnext_size(s->sType),al=(sz+7)&~(size_t)7;
          auto*c=(VkBaseOutStructure*)(pb+po); po+=al; memcpy(c,s,sz); c->pNext=(VkBaseOutStructure*)s->pNext;
          if((int)s->sType==VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO){ auto*t=(VkTimelineSemaphoreSubmitInfo*)c; if(t->waitSemaphoreValueCount&&t->pWaitSemaphoreValues){ u32 tn=t->waitSemaphoreValueCount<cnt?t->waitSemaphoreValueCount:cnt,tk=0; for(u32 j=0;j<tn;j++)if(!dr[o+j])tv[to+tk++]=t->pWaitSemaphoreValues[j]; t->waitSemaphoreValueCount=tk; t->pWaitSemaphoreValues=tk?tv+to:nullptr; to+=tk; } }
          else if((int)s->sType==VK_STRUCTURE_TYPE_DEVICE_GROUP_SUBMIT_INFO){ auto*g=(VkDeviceGroupSubmitInfo*)c; if(g->waitSemaphoreCount&&g->pWaitSemaphoreDeviceIndices){ u32 gn=g->waitSemaphoreCount<cnt?g->waitSemaphoreCount:cnt,gk=0; for(u32 j=0;j<gn;j++)if(!dr[o+j])dg[go_i+gk++]=g->pWaitSemaphoreDeviceIndices[j]; g->waitSemaphoreCount=gk; g->pWaitSemaphoreDeviceIndices=gk?dg+go_i:nullptr; go_i+=gk; } }
          if(!head)head=c; if(prev)prev->pNext=c; prev=c; if(s==last)break; }
        sb[i].pNext=head; }
      wo+=k; }
    o+=cnt; }
  VkResult r=D(vkQueueSubmit)(q,n,sb,f);
  if(dg!=dgs)free(dg); if(tv!=tvs)free(tv); if(pb!=pbs)free(pb); if(sm!=sms)free(sm); if(ws!=wss)free(ws); if(sb!=sbs)free(sb); if(bk!=bks)free(bk); if(dr!=ds)free(dr);
  if(!r)acq_commit(snap,dirty);
  return r; }
API VkResult x_vkQueueSubmit2(VkQueue q,u32 n,const VkSubmitInfo2*b,VkFence f){ auto go=D(vkQueueSubmit2); if(!go)go=D(vkQueueSubmit2KHR); if(!go)return VK_ERROR_FEATURE_NOT_PRESENT;
  if(VkResult sr=shadow_prepare_submit())return sr;
  if(!n||!b||!__atomic_load_n(&nacq,__ATOMIC_ACQUIRE))return go(q,n,b,f);
  size_t tw=0,ts=0; for(u32 i=0;i<n;i++){ if(!add_ok(tw,b[i].pWaitSemaphoreInfos?b[i].waitSemaphoreInfoCount:0)||!add_ok(ts,b[i].pSignalSemaphoreInfos?b[i].signalSemaphoreInfoCount:0))return VK_ERROR_OUT_OF_HOST_MEMORY; }
  if(!tw&&!ts)return go(q,n,b,f);
  u8 ds[64]; u8*dr=tw<=64?ds:(u8*)calloc(tw,1); if(!dr)return VK_ERROR_OUT_OF_HOST_MEMORY; bool any=false;
  AcqSem snap[64]; acq_snap(snap); u64 dirty=0;
  size_t o=0; for(u32 i=0;i<n;i++){ u32 wc=b[i].pWaitSemaphoreInfos?b[i].waitSemaphoreInfoCount:0; for(u32 j=0;j<wc;j++){ bool d=acq_sim_wait(snap,dirty,b[i].pWaitSemaphoreInfos[j].semaphore,q); dr[o+j]=d; any|=d; } if(b[i].pSignalSemaphoreInfos)for(u32 j=0;j<b[i].signalSemaphoreInfoCount;j++)acq_sim_clear(snap,dirty,b[i].pSignalSemaphoreInfos[j].semaphore); o+=wc; }
  if(!any){ if(dr!=ds)free(dr); VkResult r=go(q,n,b,f); if(!r)acq_commit(snap,dirty); return r; }
  acq_log_drop();
  VkSubmitInfo2 sbs[16]; VkSubmitInfo2*sb=n<=16?sbs:(VkSubmitInfo2*)calloc(n,sizeof *sb);
  VkSemaphoreSubmitInfo wis[64]; VkSemaphoreSubmitInfo*wi=tw<=64?wis:(VkSemaphoreSubmitInfo*)calloc(tw,sizeof *wi);
  if(!sb||!wi){ if(wi!=wis)free(wi); if(sb!=sbs)free(sb); if(dr!=ds)free(dr); return VK_ERROR_OUT_OF_HOST_MEMORY; }
  o=0; size_t wo=0;
  for(u32 i=0;i<n;i++){ sb[i]=b[i]; u32 cnt=b[i].pWaitSemaphoreInfos?b[i].waitSemaphoreInfoCount:0; bool d_i=false; for(u32 j=0;j<cnt;j++)d_i|=dr[o+j]!=0;
    if(d_i){ u32 k=0; for(u32 j=0;j<cnt;j++)if(!dr[o+j])wi[wo+k++]=b[i].pWaitSemaphoreInfos[j];
      sb[i].waitSemaphoreInfoCount=k; sb[i].pWaitSemaphoreInfos=k?wi+wo:nullptr; wo+=k; }
    o+=cnt; }
  VkResult r=go(q,n,sb,f);
  if(wi!=wis)free(wi); if(sb!=sbs)free(sb); if(dr!=ds)free(dr);
  if(!r)acq_commit(snap,dirty);
  return r; }
API VkResult x_vkQueueBindSparse(VkQueue q,u32 n,const VkBindSparseInfo*b,VkFence f){ auto go=D(vkQueueBindSparse); if(!go)return VK_ERROR_FEATURE_NOT_PRESENT; if(VkResult sr=shadow_prepare_submit())return sr; if(!n||!b||!__atomic_load_n(&nacq,__ATOMIC_ACQUIRE))return go(q,n,b,f);
  size_t tw=0,ts=0; for(u32 i=0;i<n;i++){ if(!add_ok(tw,b[i].pWaitSemaphores?b[i].waitSemaphoreCount:0)||!add_ok(ts,b[i].pSignalSemaphores?b[i].signalSemaphoreCount:0))return VK_ERROR_OUT_OF_HOST_MEMORY; }
  if(!tw&&!ts)return go(q,n,b,f);
  AcqSem snap[64]; acq_snap(snap); u64 dirty=0;
  for(u32 i=0;i<n;i++){ if(b[i].pWaitSemaphores)for(u32 j=0;j<b[i].waitSemaphoreCount;j++)acq_sim_clear(snap,dirty,b[i].pWaitSemaphores[j]); if(b[i].pSignalSemaphores)for(u32 j=0;j<b[i].signalSemaphoreCount;j++)acq_sim_clear(snap,dirty,b[i].pSignalSemaphores[j]); }
  VkResult r=go(q,n,b,f);
  if(!r)acq_commit(snap,dirty);
  return r; }
struct ReleaseSemaphore { VkSemaphore handle; bool export_failed; };
static ReleaseSemaphore release_ring[32]; static u32 release_at; static Lock release_lock;
API VkResult x_vkQueueSignalReleaseImageOHOS(VkQueue q,u32 n,const VkSemaphore*w,VkImage image,int*fd){
  if(fd)*fd=-1;
  Shadow*sh=virtio?shadow_image(image):nullptr;
  if(n&&!w){ if(sh)shadow_release(sh); return VK_ERROR_INITIALIZATION_FAILED; }
  auto submit=D(vkQueueSubmit); if(!submit){ if(sh)shadow_release(sh); return VK_ERROR_FEATURE_NOT_PRESENT; }
  VkDevice d=__atomic_load_n(&dev0,__ATOMIC_ACQUIRE);
  const bool need_export=fd||sh;
  auto create=need_export?D(vkCreateSemaphore):nullptr;
  auto get=need_export?D(vkGetSemaphoreFdKHR):nullptr;
  if(need_export&&(!d||!create||!get)){ if(sh)shadow_release(sh); return VK_ERROR_FEATURE_NOT_PRESENT; }
  VkPipelineStageFlags local[16],*st=n<=16?local:(VkPipelineStageFlags*)calloc(n,sizeof *st);
  if(!st){ if(sh)shadow_release(sh); return VK_ERROR_OUT_OF_HOST_MEMORY; }
  for(u32 i=0;i<n;i++)st[i]=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
  release_lock.lock();
  ReleaseSemaphore*s=nullptr; VkResult r=VK_SUCCESS;
  if(need_export){
    for(u32 i=0;i<32;i++){ auto&next=release_ring[release_at++&31]; if(!next.export_failed){ s=&next; break; } }
    if(!s)r=VK_ERROR_INITIALIZATION_FAILED;
    else if(!s->handle){
      VkExportSemaphoreCreateInfo e={VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,nullptr,VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
      VkSemaphoreCreateInfo c={VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,&e,0};
      r=create(d,&c,nullptr,&s->handle); if(r)s->handle=VK_NULL_HANDLE;
    }
  }
  if(!r){
    VkSubmitInfo b={VK_STRUCTURE_TYPE_SUBMIT_INFO,nullptr,n,w,st,0,nullptr,s?1u:0u,s?&s->handle:nullptr};
    r=submit(q,1,&b,VK_NULL_HANDLE);
    if(!r){
      for(u32 i=0;i<n;i++)acq_clear(w[i]);
      if(s){
        VkSemaphoreGetFdInfoKHR g={VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,nullptr,s->handle,VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
        int out=-1; r=get(d,&g,&out);
        if(!r&&out< -1)r=VK_ERROR_INVALID_EXTERNAL_HANDLE;
        if(!r&&sh){
          if(!shadow_wait_fd(out))r=VK_TIMEOUT;
          if(out>=0)close(out);
          if(!r){ submit_lock.lock(); r=shadow_copy(sh,false); submit_lock.unlock(); }
          if(!r&&fd)*fd=-1; // CPU writeback is complete, so the display fence is already signaled.
        }else if(!r&&fd)*fd=out; // -1 is a completed SYNC_FD, not an export failure.
        if(r)s->export_failed=true; // a failed export or shadow writeback makes this payload unsafe to reuse
      }
    }
  }
  release_lock.unlock();
  if(sh)shadow_release(sh);
  if(st!=local)free(st);
  if(r&&virtio){ static unsigned errors; if(__atomic_fetch_add(&errors,1,__ATOMIC_RELAXED)<4)LOG(6,"Venus release fence: %{public}d",r); }
  return r;
}
API void x_vkDestroyDevice(VkDevice d,const VkAllocationCallbacks*a){
  auto destroy=(PFN_vkDestroyDevice)device_proc(d,"vkDestroyDevice"); if(!destroy)return;
  if(d==__atomic_load_n(&dev0,__ATOMIC_ACQUIRE)){
    shadow_device_cleanup(d);
    auto drop=(PFN_vkDestroySemaphore)device_proc(d,"vkDestroySemaphore");
    release_lock.lock();
    for(auto&s:release_ring){ if(s.handle&&drop)drop(d,s.handle,nullptr); s={}; }
    release_at=0;
    __atomic_store_n(&hps,false,__ATOMIC_RELEASE);
    __atomic_store_n(&order_access,false,__ATOMIC_RELEASE);
    __atomic_store_n(&import_memory_types,0,__ATOMIC_RELEASE);
    __atomic_store_n(&dev0,(VkDevice)VK_NULL_HANDLE,__ATOMIC_RELEASE);
    release_lock.unlock();
  }
  destroy(d,a);
}
API VkResult x_vkSetFrontWindowStatusHUAWEI(VkDevice,void*){ return VK_SUCCESS; }
// ---- instance and device ----
API VkResult x_vkCreateInstance(const VkInstanceCreateInfo*c,const VkAllocationCallbacks*a,VkInstance*o){ if(!load())return VK_ERROR_INCOMPATIBLE_DRIVER; auto create=(PFN_vkCreateInstance)tu_gipa(nullptr,"vkCreateInstance"); if(!create){ LOG(6,"driver has no vkCreateInstance"); return VK_ERROR_INCOMPATIBLE_DRIVER; } VkResult r=create(c,a,o); if(!r)inst=*o; else LOG(6,"instance: %{public}d",r); return r; }
static const VkExtensionProperties own[]={{"VK_OHOS_native_buffer",11},{"VK_OHOS_external_memory",1}};
static const char*const need[]={"VK_KHR_external_memory_fd","VK_EXT_external_memory_dma_buf","VK_EXT_image_drm_format_modifier","VK_KHR_external_semaphore_fd","VK_KHR_external_fence_fd"};
static const char foreign_queue[]="VK_EXT_queue_family_foreign";
static const char push_descriptor[]="VK_KHR_push_descriptor";
// ARM and EXT are aliases for the same feature and pipeline bit; enable only the advertised alias.
static const char order_ext[]="VK_EXT_rasterization_order_attachment_access";
static const char order_arm[]="VK_ARM_rasterization_order_attachment_access";
static bool ext_has(const VkExtensionProperties*e,u32 n,const char*name){ for(u32 i=0;i<n;i++)if(!strcmp(e[i].extensionName,name))return true; return false; }
static bool name_has(const char*const*e,u32 n,const char*name){ for(u32 i=0;e&&i<n;i++)if(!strcmp(e[i],name))return true; return false; }
static const char*order_extension(const VkDeviceCreateInfo*c,const VkExtensionProperties*e,u32 n){
  if(name_has(c->ppEnabledExtensionNames,c->enabledExtensionCount,order_ext))return ext_has(e,n,order_ext)?order_ext:nullptr;
  if(name_has(c->ppEnabledExtensionNames,c->enabledExtensionCount,order_arm))return ext_has(e,n,order_arm)?order_arm:nullptr;
  if(ext_has(e,n,order_ext))return order_ext;
  if(ext_has(e,n,order_arm))return order_arm;
  return nullptr;
}
static const VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT*order_feature(const void*p){
  auto*f=(const VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT*)find(p,VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_FEATURES_EXT);
  if(f)return f;
  for(auto*s=(const VkBaseInStructure*)p;s;s=s->pNext)if(s->sType==VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2)
    if((f=(const VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT*)find(s->pNext,VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_FEATURES_EXT)))return f;
  return nullptr;
}
static bool order_available(VkPhysicalDevice p){
  auto query=I(vkGetPhysicalDeviceFeatures2); if(!query)query=(PFN_vkGetPhysicalDeviceFeatures2)I(vkGetPhysicalDeviceFeatures2KHR); if(!query)return false;
  VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT order={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_FEATURES_EXT};
  VkPhysicalDeviceFeatures2 features={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,&order};
  query(p,&features);
  return order.rasterizationOrderColorAttachmentAccess==VK_TRUE;
}
static bool bridge_extensions(const VkExtensionProperties*e,u32 n){
  for(auto*s:need)if(!ext_has(e,n,s)){ if(virtio)LOG(6,"Venus cannot import HarmonyOS buffers: missing %{public}s",s); return false; }
  if(virtio&&!ext_has(e,n,foreign_queue)){ LOG(6,"Venus cannot import HarmonyOS buffers: missing %{public}s",foreign_queue); return false; }
  return true;
}
// Test the actual handle type, not just the presence of the FD extensions. OHOS
// can acquire into a binary semaphore, a fence, or both, and releases a SYNC_FD.
static bool bridge_sync(VkPhysicalDevice p){
  auto semaphore=I(vkGetPhysicalDeviceExternalSemaphoreProperties);
  if(!semaphore)semaphore=I(vkGetPhysicalDeviceExternalSemaphorePropertiesKHR);
  auto fence=I(vkGetPhysicalDeviceExternalFenceProperties);
  if(!fence)fence=I(vkGetPhysicalDeviceExternalFencePropertiesKHR);
  if(!semaphore||!fence){ LOG(6,"Venus cannot query external semaphore and fence capabilities"); return false; }
  const VkPhysicalDeviceExternalSemaphoreInfo si={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,nullptr,VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
  const VkPhysicalDeviceExternalFenceInfo fi={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_FENCE_INFO,nullptr,VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT};
  VkExternalSemaphoreProperties sp={VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
  VkExternalFenceProperties fp={VK_STRUCTURE_TYPE_EXTERNAL_FENCE_PROPERTIES};
  semaphore(p,&si,&sp); fence(p,&fi,&fp);
  constexpr auto sem=VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT|VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT;
  if((sp.externalSemaphoreFeatures&sem)==sem&&(fp.externalFenceFeatures&VK_EXTERNAL_FENCE_FEATURE_IMPORTABLE_BIT))return true;
  LOG(6,"Venus SYNC_FD unsupported: semaphore features %#x, fence features %#x",sp.externalSemaphoreFeatures,fp.externalFenceFeatures);
  return false;
}
// Core 1.0 commands used by the renderer wrappers and FD commands used by the
// native-buffer bridge. Promoted commands and HPS are checked at their own use sites.
static const char*const device_procs[]={
 "vkAllocateMemory","vkBeginCommandBuffer","vkBindImageMemory","vkBindImageMemory2","vkCmdBeginRenderPass","vkCmdBindDescriptorSets","vkCmdBindPipeline",
 "vkCmdBlitImage","vkCmdDispatch","vkCmdDraw","vkCmdEndRenderPass","vkCmdPipelineBarrier","vkCmdPushConstants","vkCmdSetScissor","vkCmdSetViewport",
 "vkCreateComputePipelines","vkCreateDescriptorSetLayout","vkCreateGraphicsPipelines","vkCreateImage","vkCreateImageView","vkCreatePipelineLayout",
 "vkCreateRenderPass","vkCreateSemaphore","vkCreateSampler","vkCreateShaderModule","vkDestroyDevice","vkDestroyImage","vkDestroyPipeline",
 "vkDestroyRenderPass","vkDestroySemaphore","vkDestroyShaderModule","vkEndCommandBuffer","vkFlushMappedMemoryRanges","vkFreeMemory",
 "vkGetImageMemoryRequirements","vkGetImageSubresourceLayout","vkGetRenderAreaGranularity","vkInvalidateMappedMemoryRanges",
 "vkGetMemoryFdPropertiesKHR","vkGetSemaphoreFdKHR","vkImportFenceFdKHR","vkImportSemaphoreFdKHR","vkMapMemory","vkQueueSubmit","vkUnmapMemory"
};
static bool bridge_dispatch(VkDevice d){
  for(auto*n:device_procs)if(!device_proc(d,n)){ LOG(6,"Venus bridge cannot start: missing entrypoint %{public}s",n); return false; }
  return true;
}
static bool hps_dispatch(VkDevice d){
  static const char*const procs[]={"vkCmdDispatch","vkCmdDraw","vkCmdEndRenderPass","vkCmdPipelineBarrier","vkCmdPushDescriptorSetKHR",
    "vkCreateComputePipelines","vkCreateDescriptorSetLayout","vkCreatePipelineLayout","vkCreateSampler","vkDestroyPipeline",
    "vkGetImageMemoryRequirements"};
  for(auto*n:procs)if(!device_proc(d,n))return false;
  return I(vkEnumeratePhysicalDevices)&&I(vkGetPhysicalDeviceProperties)&&I(vkGetPhysicalDeviceMemoryProperties);
}
API VkResult x_vkEnumerateDeviceExtensionProperties(VkPhysicalDevice p,const char*layer,u32*n,VkExtensionProperties*o){ auto f=I(vkEnumerateDeviceExtensionProperties); if(!f||!n)return VK_ERROR_INCOMPATIBLE_DRIVER; u32 k=0; VkResult r=f(p,layer,&k,nullptr); if(r)return r; VkExtensionProperties*t=k?(VkExtensionProperties*)calloc(k,sizeof(VkExtensionProperties)):nullptr; if(k&&!t)return VK_ERROR_OUT_OF_HOST_MEMORY; r=f(p,layer,&k,t); if(r){ free(t); return r; } bool bridge=!layer&&bridge_extensions(t,k); u32 total=k+(bridge?2:0); if(!o)*n=total; else { u32 cap=*n,c=cap<total?cap:total,base=c<k?c:k; if(base)memcpy(o,t,base*sizeof *t); if(c>k)memcpy(o+k,own,(c-k)*sizeof *o); *n=c; r=c<total?VK_INCOMPLETE:VK_SUCCESS; } free(t); return r; }
API VkResult x_vkCreateDevice(VkPhysicalDevice p,const VkDeviceCreateInfo*c,const VkAllocationCallbacks*a,VkDevice*o){
  if(!c||!o)return VK_ERROR_INITIALIZATION_FAILED;
  u32 en=0; auto enumerate=I(vkEnumerateDeviceExtensionProperties); if(!enumerate)return VK_ERROR_INCOMPATIBLE_DRIVER;
  VkResult r=enumerate(p,nullptr,&en,nullptr); if(r)return r;
  VkExtensionProperties*available=en?(VkExtensionProperties*)calloc(en,sizeof(VkExtensionProperties)):nullptr;
  if(en&&!available)return VK_ERROR_OUT_OF_HOST_MEMORY;
  r=enumerate(p,nullptr,&en,available);
  const bool bridge=r==VK_SUCCESS&&bridge_extensions(available,en);
  const bool push=r==VK_SUCCESS&&ext_has(available,en,push_descriptor);
  const char*order=r==VK_SUCCESS?order_extension(c,available,en):nullptr;
  const bool order_supported=order&&order_available(p);
  free(available);
  if(r)return r;
  if(!bridge||(virtio&&!bridge_sync(p)))return VK_ERROR_FEATURE_NOT_PRESENT;
  const u32 venus_types=virtio?query_import_types(p):0;
  if(virtio)dprintf(2,"msh-vk Venus memory types: import=0x%x\n",venus_types);
  VkDeviceCreateInfo k=*c; const char**e=(const char**)calloc(k.enabledExtensionCount+16,sizeof(char*)); if(!e)return VK_ERROR_OUT_OF_HOST_MEMORY;
  u32 n=0;
  for(u32 i=0;i<c->enabledExtensionCount;i++)if(!strstr(c->ppEnabledExtensionNames[i],"_OHOS_")&&!strstr(c->ppEnabledExtensionNames[i],"_HUAWEI_"))e[n++]=c->ppEnabledExtensionNames[i];
  auto enable=[&](const char*s){ for(u32 i=0;i<n;i++)if(!strcmp(e[i],s))return; e[n++]=s; };
  for(auto*s:need)enable(s);
  if(virtio)enable(foreign_queue);
  if(push)enable(push_descriptor);
  VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT order_ci={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_FEATURES_EXT};
  const auto*given_order=order_feature(c->pNext);
  const bool order_enabled=order_supported&&(given_order?given_order->rasterizationOrderColorAttachmentAccess==VK_TRUE:true);
  if(order_enabled){
    enable(order);
    if(!given_order){ order_ci.pNext=(void*)k.pNext; order_ci.rasterizationOrderColorAttachmentAccess=VK_TRUE; k.pNext=&order_ci; }
  }
  k.enabledExtensionCount=n; k.ppEnabledExtensionNames=e;
  auto create=I(vkCreateDevice); auto get=I(vkGetDeviceProcAddr);
  if(!create||!get){ free(e); return VK_ERROR_INCOMPATIBLE_DRIVER; }
  __atomic_store_n(&tu_gdpa,get,__ATOMIC_RELEASE);
  r=create(p,&k,a,o);
  if(!r&&virtio&&!bridge_dispatch(*o)){
    auto destroy=(PFN_vkDestroyDevice)device_proc(*o,"vkDestroyDevice");
    if(!destroy)destroy=I(vkDestroyDevice);
    if(destroy)destroy(*o,a); else LOG(6,"Venus returned a device without vkDestroyDevice");
    *o=VK_NULL_HANDLE; r=VK_ERROR_FEATURE_NOT_PRESENT;
  }
  if(!r){
    VkDevice empty=VK_NULL_HANDLE;
    if(__atomic_compare_exchange_n(&dev0,&empty,*o,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED)){
      __atomic_store_n(&hps,push&&hps_dispatch(*o),__ATOMIC_RELEASE);
      __atomic_store_n(&order_access,order_enabled,__ATOMIC_RELEASE);
      if(virtio)__atomic_store_n(&import_memory_types,venus_types,__ATOMIC_RELEASE);
      if(virtio&&!hps)LOG(4,"Venus HPS blur unavailable");
      if(virtio&&__atomic_load_n(&order_access,__ATOMIC_ACQUIRE))LOG(4,"Venus rasterization-order attachment access enabled via %{public}s",order);
    }
    if(virtio)LOG(4,"Venus device bridge ready");
  }
  else { LOG(6,"device: %{public}d",r); for(u32 i=0;i<n;i++)LOG(5,"asked for %{public}s",e[i]); }
  free(e); return r;
}
#include "blur.h"
// ---- entry points ----
// A shader that reads the pixel it draws over (an input attachment that is also the target): DDGR counts the edges of its paths that way, triangle over triangle.
// Huawei's GPU keeps their order by itself, others only where the extension feature, render-pass subpass and pipeline ask for it; without it icons and other paths vanish.
static VkShaderModule fetchers[256]; static struct Cnt{ int v; void operator++(int){ __atomic_add_fetch(&v,1,__ATOMIC_ACQ_REL); } void operator--(int){ __atomic_sub_fetch(&v,1,__ATOMIC_ACQ_REL); } operator int(){ return __atomic_load_n(&v,__ATOMIC_ACQUIRE); } } nfetch;
API VkResult x_vkCreateShaderModule(VkDevice d,const VkShaderModuleCreateInfo*c,const VkAllocationCallbacks*a,VkShaderModule*o){ VkResult r=D(vkCreateShaderModule)(d,c,a,o); if(!r)for(size_t i=5;i+1<c->codeSize/4&&c->pCode[i]==0x20011;i+=2)if(c->pCode[i+1]==40){ for(auto&f:fetchers){ VkShaderModule z=VK_NULL_HANDLE; if(__atomic_compare_exchange_n(&f,&z,*o,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)){ nfetch++; break; } } break; } return r; }
API void x_vkDestroyShaderModule(VkDevice d,VkShaderModule m,const VkAllocationCallbacks*a){ if(m&&nfetch)for(auto&f:fetchers)if(__atomic_load_n(&f,__ATOMIC_ACQUIRE)==m){ __atomic_store_n(&f,(VkShaderModule)VK_NULL_HANDLE,__ATOMIC_RELEASE); nfetch--; } D(vkDestroyShaderModule)(d,m,a); }
API VkResult x_vkCreateGraphicsPipelines(VkDevice d,VkPipelineCache pc,u32 n,const VkGraphicsPipelineCreateInfo*ci,const VkAllocationCallbacks*a,VkPipeline*o){ if(d!=__atomic_load_n(&dev0,__ATOMIC_ACQUIRE)||!__atomic_load_n(&order_access,__ATOMIC_ACQUIRE)||!nfetch||n>16){ auto create=D(vkCreateGraphicsPipelines); if(!create)return VK_ERROR_INITIALIZATION_FAILED; VkResult r=create(d,pc,n,ci,a,o); if(r&&virtio){ static u32 said; if(__atomic_fetch_add(&said,1,__ATOMIC_RELAXED)<8)dprintf(2,"msh-vk Venus createGraphicsPipelines: count=%u result=%d order=%d\n",n,r,__atomic_load_n(&order_access,__ATOMIC_ACQUIRE)); } return r; } VkGraphicsPipelineCreateInfo k[16]; VkPipelineColorBlendStateCreateInfo b[16]; for(u32 i=0;i<n;i++){ k[i]=ci[i]; bool reads=false; for(u32 j=0;j<k[i].stageCount;j++)if(k[i].pStages[j].stage==VK_SHADER_STAGE_FRAGMENT_BIT&&k[i].pStages[j].module)for(auto&f:fetchers)reads|=__atomic_load_n(&f,__ATOMIC_ACQUIRE)==k[i].pStages[j].module; if(k[i].renderPass&&reads&&k[i].pColorBlendState&&k[i].pColorBlendState->attachmentCount){ b[i]=*k[i].pColorBlendState; b[i].flags|=VK_PIPELINE_COLOR_BLEND_STATE_CREATE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_BIT_EXT; k[i].pColorBlendState=&b[i]; } } return D(vkCreateGraphicsPipelines)(d,pc,n,k,a,o); }

// Smaller and smaller copies of a picture (its mip levels): DDGR halves the sides until both are 0, although a side is never less than 1. For a picture of 150 x 1250 the ninth level is asked for as 0 x 4.
// Turnip takes the last column to be 0-1, the GPU writes 16384 pixels a row far behind the picture and hangs, and with it HarmonyOS' whole screen (the clock's list did it). A side of 0 becomes 1; what cannot be put right is left out.
static bool thick(VkOffset3D*o){ if(o[0].x==o[1].x){ if(o[0].x)return false; o[1].x=1; } if(o[0].y==o[1].y){ if(o[0].y)return false; o[1].y=1; } return true; }
template<class R> static bool thin(const R*r,u32 n){ auto none=[](const VkOffset3D*o){ return o[0].x==o[1].x||o[0].y==o[1].y; }; for(u32 i=0;i<n;i++)if(none(r[i].srcOffsets)||none(r[i].dstOffsets))return true; return false; }
API void x_vkCmdBlitImage(VkCommandBuffer c,VkImage s,VkImageLayout sl,VkImage t,VkImageLayout tl,u32 n,const VkImageBlit*r,VkFilter f){ if(!thin(r,n)){ D(vkCmdBlitImage)(c,s,sl,t,tl,n,r,f); return; } for(u32 i=0;i<n;i++){ VkImageBlit k=r[i]; if(thick(k.srcOffsets)&&thick(k.dstOffsets))D(vkCmdBlitImage)(c,s,sl,t,tl,1,&k,f); } }
API void x_vkCmdBlitImage2(VkCommandBuffer c,const VkBlitImageInfo2*b){ auto go=D(vkCmdBlitImage2); if(!go)go=D(vkCmdBlitImage2KHR); if(!go){ static bool said; if(!said){ said=true; LOG(6,"no vkCmdBlitImage2 entrypoint"); } return; } if(!thin(b->pRegions,b->regionCount)){ go(c,b); return; } for(u32 i=0;i<b->regionCount;i++){ VkImageBlit2 k=b->pRegions[i]; VkBlitImageInfo2 o=*b; o.regionCount=1; o.pRegions=&k; if(thick(k.srcOffsets)&&thick(k.dstOffsets))go(c,&o); } }

struct Ent { const char*n; PFN_vkVoidFunction f; };
#define E(n) {#n,(PFN_vkVoidFunction)x_##n}
static VKAPI_ATTR PFN_vkVoidFunction x_vkGetInstanceProcAddr(VkInstance,const char*n); static VKAPI_ATTR PFN_vkVoidFunction x_vkGetDeviceProcAddr(VkDevice,const char*n);
// 0 for the renderer, because with a tile size it leaves out everything between several changed places and counts on an addition of Huawei's to keep it.
// When the clock and the text cursor changed together, the box around both lost its icons, texts and windows.
API void x_vkGetRenderAreaGranularity(VkDevice d,VkRenderPass p,VkExtent2D*g){
  if(!g)return;
  if(render_service()){ *g={0,0}; return; }
  auto go=D(vkGetRenderAreaGranularity); if(go)go(d,p,g); else *g={0,0};
}
static const Ent mine[]={E(vkGetInstanceProcAddr),E(vkGetRenderAreaGranularity),E(vkGetDeviceProcAddr),E(vkCreateInstance),E(vkCreateDevice),E(vkDestroyDevice),E(vkEnumerateDeviceExtensionProperties),E(vkGetPhysicalDeviceImageFormatProperties2),{"vkGetPhysicalDeviceImageFormatProperties2KHR",(PFN_vkVoidFunction)x_vkGetPhysicalDeviceImageFormatProperties2},E(vkAllocateMemory),E(vkFreeMemory),E(vkCreateImage),E(vkDestroyImage),E(vkBindImageMemory),E(vkBindImageMemory2),{"vkBindImageMemory2KHR",(PFN_vkVoidFunction)x_vkBindImageMemory2},E(vkCreateImageView),E(vkCreateSamplerYcbcrConversion),{"vkCreateSamplerYcbcrConversionKHR",(PFN_vkVoidFunction)x_vkCreateSamplerYcbcrConversion},
 E(vkQueryHpsEffectTypeHUAWEI),E(vkGetBlurImageSizeHUAWEI),E(vkCmdDrawImageEffectHUAWEI),E(vkCmdBeginRenderPass),E(vkCmdBeginRenderPass2),{"vkCmdBeginRenderPass2KHR",(PFN_vkVoidFunction)x_vkCmdBeginRenderPass2},E(vkBeginCommandBuffer),E(vkEndCommandBuffer),E(vkCmdPushConstants),E(vkCmdBindDescriptorSets),E(vkCreateRenderPass),E(vkCreateRenderPass2),{"vkCreateRenderPass2KHR",(PFN_vkVoidFunction)x_vkCreateRenderPass2},E(vkDestroyRenderPass),E(vkDestroyDevice),E(vkCmdBindPipeline),E(vkCmdSetViewport),E(vkCmdSetScissor),E(vkCreateShaderModule),E(vkDestroyShaderModule),E(vkCreateGraphicsPipelines),E(vkGetMemoryFdPropertiesKHR),E(vkCmdBlitImage),E(vkCmdBlitImage2),{"vkCmdBlitImage2KHR",(PFN_vkVoidFunction)x_vkCmdBlitImage2},E(vkDestroySemaphore),E(vkImportSemaphoreFdKHR),E(vkCreateSamplerYcbcrConversion),{"vkCreateSamplerYcbcrConversionKHR",(PFN_vkVoidFunction)x_vkCreateSamplerYcbcrConversion},E(vkQueueSubmit),E(vkQueueSubmit2),{"vkQueueSubmit2KHR",(PFN_vkVoidFunction)x_vkQueueSubmit2},E(vkQueueBindSparse),E(vkGetNativeBufferPropertiesOHOS),E(vkGetMemoryNativeBufferOHOS),E(vkGetSwapchainGrallocUsageOHOS),E(vkAcquireImageOHOS),E(vkQueueSignalReleaseImageOHOS),E(vkSetFrontWindowStatusHUAWEI)};
static PFN_vkVoidFunction look(const char*n){ for(auto&e:mine)if(!strcmp(e.n,n))return e.f; return nullptr; }
static VKAPI_ATTR PFN_vkVoidFunction x_vkGetInstanceProcAddr(VkInstance i,const char*n){ if(!n||!load())return nullptr; if(auto f=look(n))return f; return tu_gipa(i,n); }
static VKAPI_ATTR PFN_vkVoidFunction x_vkGetDeviceProcAddr(VkDevice d,const char*n){ if(!n)return nullptr; if(auto f=look(n))return f; if(!tu_gdpa)tu_gdpa=I(vkGetDeviceProcAddr); return tu_gdpa?tu_gdpa(d,n):nullptr; }
EXPORT PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance i,const char*n){ return x_vkGetInstanceProcAddr(i,n); }
EXPORT PFN_vkVoidFunction vk_icdGetPhysicalDeviceProcAddr(VkInstance i,const char*n){
  if(!n||!load())return nullptr;
  if(!strncmp(n,"vkGetPhysicalDevice",19)||!strcmp(n,"vkEnumerateDeviceExtensionProperties")||!strcmp(n,"vkCreateDevice"))if(auto f=look(n))return f;
  return tu_gpdpa?tu_gpdpa(i,n):nullptr;
}
EXPORT VkResult vk_icdNegotiateLoaderICDInterfaceVersion(u32*v){ if(!v)return VK_ERROR_INITIALIZATION_FAILED; if(*v>5)*v=5; return VK_SUCCESS; }
