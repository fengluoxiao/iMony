// Run inside HarmonyOS. Use a disposable Android screen buffer; never register a display.
#include "link.h"
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_OHOS
#include <vulkan/vulkan.h>
#include <drm/drm_fourcc.h>
#include <drm/virtgpu_drm.h>
#include <linux/dma-buf.h>
#include <linux/sync_file.h>
#include <signal.h>

static constexpr u32 width=64,height=64,format=12,stride=256;
static constexpr u64 usage=0x540;
static constexpr VkFormat rgba=VK_FORMAT_R8G8B8A8_UNORM;
static constexpr VkImageUsageFlags image_usage=VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
using AcquireImageOHOS=VkResult(VKAPI_PTR*)(VkDevice,VkImage,int32_t,VkSemaphore,VkFence);
using ReleaseImageOHOS=VkResult(VKAPI_PTR*)(VkQueue,u32,const VkSemaphore*,VkImage,int32_t*);

struct NativeBufferConfig {
  int32_t width,height,format,usage,stride;
};

struct NativeBuffer {
  using Alloc=OH_NativeBuffer*(*)(const NativeBufferConfig*);
  using GetHandle=const BufferHandle*(*)(const OH_NativeBuffer*);
  using Map=int32_t(*)(OH_NativeBuffer*,void**);
  using Unmap=int32_t(*)(OH_NativeBuffer*);
  using Unreference=int32_t(*)(OH_NativeBuffer*);

  void*library=nullptr;
  OH_NativeBuffer*buffer=nullptr;
  const BufferHandle*handle=nullptr;
  Alloc alloc=nullptr;
  GetHandle get_handle=nullptr;
  Map map_fn=nullptr;
  Unmap unmap_fn=nullptr;
  Unreference unreference=nullptr;
  bool mapped=false;

  ~NativeBuffer(){
    if(mapped&&unmap_fn)unmap_fn(buffer);
    if(buffer&&unreference)unreference(buffer);
    if(library)dlclose(library);
  }

  bool open(){
    static const char*const names[]={
      "libnative_buffer.so","libnative_buffer.z.so","libsurface.z.so",
      "/system/lib64/libnative_buffer.so","/system/lib64/libnative_buffer.z.so",
      "/system/lib64/libsurface.z.so"
    };
    for(auto name:names){
      void*library_candidate=dlopen(name,RTLD_NOW|RTLD_LOCAL);
      if(!library_candidate)continue;
      auto alloc_candidate=(Alloc)dlsym(library_candidate,"OH_NativeBuffer_Alloc");
      auto handle_candidate=(GetHandle)dlsym(library_candidate,"OH_NativeBuffer_GetBufferHandle");
      auto map_candidate=(Map)dlsym(library_candidate,"OH_NativeBuffer_Map");
      auto unmap_candidate=(Unmap)dlsym(library_candidate,"OH_NativeBuffer_Unmap");
      auto unref_candidate=(Unreference)dlsym(library_candidate,"OH_NativeBuffer_Unreference");
      if(alloc_candidate&&handle_candidate&&map_candidate&&unmap_candidate&&unref_candidate){
        library=library_candidate; alloc=alloc_candidate; get_handle=handle_candidate;
        map_fn=map_candidate; unmap_fn=unmap_candidate; unreference=unref_candidate;
        printf("OH_NativeBuffer library: %s\n",name);
        return true;
      }
      dlclose(library_candidate);
    }
    puts("FAIL: no OH_NativeBuffer library exports Alloc/GetBufferHandle/Map/Unmap/Unreference");
    return false;
  }

  bool allocate(){
    const NativeBufferConfig config{width,height,format,0xb,0};
    buffer=alloc(&config);
    if(!buffer){ puts("FAIL: OH_NativeBuffer_Alloc returned null"); return false; }
    handle=get_handle(buffer);
    if(!handle||handle->fd<0||handle->width!=width||handle->height!=height||
       handle->format!=format||handle->stride<(int)width*4||
       handle->size<handle->stride*(int)height){
      printf("FAIL: OH_NativeBuffer_GetBufferHandle returned invalid geometry\n");
      return false;
    }
    printf("OH_NativeBuffer: fd=%d size=%d %dx%d stride=%d format=%d usage=%#llx\n",
      handle->fd,handle->size,handle->width,handle->height,handle->stride,
      handle->format,(unsigned long long)handle->usage);
    return true;
  }

  bool write(const u8 pixel[4],const char*label){
    void*address=nullptr;
    if(map_fn(buffer,&address)||!address){ puts("FAIL: OH_NativeBuffer_Map failed"); return false; }
    mapped=true;
    for(int y=0;y<handle->height;y++)for(int x=0;x<handle->width;x++)
      memcpy((u8*)address+(u64)y*handle->stride+(u64)x*4,pixel,4);
    int r=unmap_fn(buffer);
    mapped=false;
    if(r){ printf("FAIL: OH_NativeBuffer_Unmap after %s: %d\n",label,r); return false; }
    printf("OH_NativeBuffer CPU write: %s\n",label);
    return true;
  }
};

static bool vk_ok(const char*call,VkResult r){ printf("%s: VkResult=%d\n",call,r); return r==VK_SUCCESS; }
static void timeout(int){ static const char message[]="FAIL: guest smoke timed out in the last reported step\n"; write(STDERR_FILENO,message,sizeof message-1); _exit(124); }

static bool probe_drm(){
  const char*path="/dev/dri/renderD128";
  int fd=open(path,O_RDWR|O_CLOEXEC);
  if(fd<0){ printf("DRM %s: %s\n",path,strerror(errno)); return false; }
  char name[64]={}; drm_version v={}; v.name=name; v.name_len=sizeof name-1;
  int r=ioctl(fd,DRM_IOCTL_VERSION,&v);
  if(r<0)printf("DRM_IOCTL_VERSION: %s\n",strerror(errno));
  else printf("DRM %s: %s %d.%d.%d\n",path,name,v.version_major,v.version_minor,v.version_patchlevel);
  if(r||strcmp(name,"virtio_gpu")){ close(fd); return false; }
  auto get=[fd](u64 param,const char*label){
    u64 value=0; drm_virtgpu_getparam p={param,(uintptr_t)&value};
    if(ioctl(fd,DRM_IOCTL_VIRTGPU_GETPARAM,&p)<0){ printf("DRM %s: %s\n",label,strerror(errno)); return (u64)0; }
    printf("DRM %s: %#llx\n",label,(unsigned long long)value); return value;
  };
  // Match virtgpu_init_params and virtgpu_init_capset in the pinned Mesa Venus.
  bool supported=get(VIRTGPU_PARAM_3D_FEATURES,"3D_FEATURES")!=0;
  supported&=get(VIRTGPU_PARAM_CAPSET_QUERY_FIX,"CAPSET_QUERY_FIX")!=0;
  supported&=get(VIRTGPU_PARAM_RESOURCE_BLOB,"RESOURCE_BLOB")!=0;
  supported&=get(VIRTGPU_PARAM_CONTEXT_INIT,"CONTEXT_INIT")!=0;
  // Downstream GUEST_VRAM (9) is only meaningful when HOST_VISIBLE is zero.
  supported&=get(VIRTGPU_PARAM_HOST_VISIBLE,"HOST_VISIBLE")||get(9,"GUEST_VRAM");
  get(VIRTGPU_PARAM_CROSS_DEVICE,"CROSS_DEVICE (optional)");
  get(VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs,"SUPPORTED_CAPSET_IDS (Venus is bit 4)");
  u32 wire=0; drm_virtgpu_get_caps caps={4,0,(uintptr_t)&wire,sizeof wire,0};
  r=ioctl(fd,DRM_IOCTL_VIRTGPU_GET_CAPS,&caps);
  if(r<0)printf("DRM GET_CAPS(Venus v0): %s\n",strerror(errno));
  else printf("DRM GET_CAPS(Venus v0): wire version=%u\n",wire);
  close(fd); return supported&&!r&&wire;
}

struct ScreenBuffer {
  int fd=-1;
  ~ScreenBuffer(){ if(fd>=0){ screen_free(fd,format,usage); close(fd); } }
};

struct SyncFd {
  int fd=-1;
  ~SyncFd(){ if(fd>=0)close(fd); }
  int take(){ int f=fd; fd=-1; return f; }
};

static bool sync_file(int fd,const char*what){
  if(fd==-1){ printf("%s: already signaled (-1)\n",what); return true; }
  sync_file_info info={};
  if(fd<0||ioctl(fd,SYNC_IOC_FILE_INFO,&info)<0){ printf("FAIL: %s is not a sync_file (fd=%d)\n",what,fd); return false; }
  printf("%s: sync_file fd=%d status=%d fences=%u\n",what,fd,info.status,info.num_fences);
  return info.status>=0;
}

static bool wait_release_fd(int fd){
  if(fd<0)return fd==-1;
  pollfd p={fd,POLLIN,0}; int ready;
  do ready=poll(&p,1,2000); while(ready<0&&errno==EINTR);
  printf("release sync_file poll: %d revents=0x%x\n",ready,p.revents);
  return ready==1&&(p.revents&POLLIN)&&!(p.revents&(POLLERR|POLLNVAL|POLLHUP));
}

static bool pixels_match(const u8*base,u64 pitch,const u8 expected[4],const char*label){
  bool match=true;
  for(u32 y=0;y<height&&match;y++)for(u32 x=0;x<width;x++){
    const u8*pixel=base+y*pitch+x*4;
    if(memcmp(pixel,expected,4)){
      printf("FAIL: %s at %u,%u: %u %u %u %u, expected %u %u %u %u\n",label,x,y,
        (u32)pixel[0],(u32)pixel[1],(u32)pixel[2],(u32)pixel[3],
        (u32)expected[0],(u32)expected[1],(u32)expected[2],(u32)expected[3]);
      match=false; break;
    }
  }
  return match;
}

static bool readback(int fd,const u8 expected[4],const char*label){
  void*p=mmap(nullptr,stride*height,PROT_READ,MAP_SHARED,fd,0);
  if(p==MAP_FAILED){ printf("FAIL: dma-buf readback mmap: %s\n",strerror(errno)); return false; }
  dma_buf_sync sync={DMA_BUF_SYNC_START|DMA_BUF_SYNC_READ};
  int r; do r=ioctl(fd,DMA_BUF_IOCTL_SYNC,&sync); while(r<0&&errno==EINTR);
  if(r<0&&errno!=ENOTTY&&errno!=EINVAL){ printf("FAIL: begin dma-buf CPU readback: %s\n",strerror(errno)); munmap(p,stride*height); return false; }
  const bool synced=r==0;
  bool match=pixels_match((const u8*)p,stride,expected,label);
  if(synced){
    sync.flags=DMA_BUF_SYNC_END|DMA_BUF_SYNC_READ;
    do r=ioctl(fd,DMA_BUF_IOCTL_SYNC,&sync); while(r<0&&errno==EINTR);
  }else r=0;
  munmap(p,stride*height);
  if(r<0){ printf("FAIL: end dma-buf CPU access: %s\n",strerror(errno)); return false; }
  if(match)printf("CPU readback: %s pixels match\n",label);
  return match;
}

static bool probe_rgba(VkPhysicalDevice physical,PFN_vkGetPhysicalDeviceImageFormatProperties2 query,bool ohos){
  VkPhysicalDeviceImageDrmFormatModifierInfoEXT mod={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,nullptr,DRM_FORMAT_MOD_LINEAR,VK_SHARING_MODE_EXCLUSIVE};
  auto handle=ohos?VK_EXTERNAL_MEMORY_HANDLE_TYPE_OH_NATIVE_BUFFER_BIT_OHOS:VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
  VkPhysicalDeviceExternalImageFormatInfo e={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,ohos?nullptr:&mod,handle};
  VkPhysicalDeviceImageFormatInfo2 in={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,&e,rgba,VK_IMAGE_TYPE_2D,ohos?VK_IMAGE_TILING_OPTIMAL:VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,image_usage,0};
  VkNativeBufferUsageOHOS native_usage={VK_STRUCTURE_TYPE_NATIVE_BUFFER_USAGE_OHOS};
  VkExternalImageFormatProperties external={VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,ohos?&native_usage:nullptr};
  VkImageFormatProperties2 out={VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,&external};
  if(!vk_ok(ohos?"RGBA8 OHOS external image format":"RGBA8 linear DRM dma-buf image format",query(physical,&in,&out)))return false;
  const auto&props=external.externalMemoryProperties;
  printf("%s external memory: features=%#x compatible=%#x\n",ohos?"OHOS":"DMA_BUF",props.externalMemoryFeatures,props.compatibleHandleTypes);
  const auto&image=out.imageFormatProperties;
  if(!(props.externalMemoryFeatures&VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)||!(props.compatibleHandleTypes&handle)||image.maxExtent.width<width||image.maxExtent.height<height||!(image.sampleCounts&VK_SAMPLE_COUNT_1_BIT)){
    puts("FAIL: RGBA8 screen buffer is not importable with the requested size/usage"); return false;
  }
  // Venus may require a dedicated image allocation. The bridge supplies
  // VkMemoryDedicatedAllocateInfo when it imports the screen dma-buf, so this
  // feature is valid and must not be reported as a probe failure.
  if(props.externalMemoryFeatures&VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT)
    puts("RGBA8 import: dedicated-only allocation required (bridge will bind a dedicated image allocation)");
  return true;
}

struct Vulkan {
  void*loader=nullptr;
  PFN_vkGetInstanceProcAddr gi=nullptr;
  PFN_vkGetDeviceProcAddr gd=nullptr;
  VkInstance instance=VK_NULL_HANDLE;
  VkDevice device=VK_NULL_HANDLE;
  VkCommandPool pool=VK_NULL_HANDLE;
  VkImage image=VK_NULL_HANDLE;
  VkImage native_image=VK_NULL_HANDLE;
  VkDeviceMemory native_memory=VK_NULL_HANDLE;
  VkImage readback_image=VK_NULL_HANDLE;
  VkDeviceMemory readback_memory=VK_NULL_HANDLE;
  VkFence fence=VK_NULL_HANDLE;
  VkSemaphore sem[3]={};
  bool pending=false;

  ~Vulkan(){
    // Don't destroy in-flight objects if a GPU wait failed. The process is about to leave.
    if(pending)return;
    if(device&&gd){
      if(auto f=(PFN_vkDestroySemaphore)gd(device,"vkDestroySemaphore"))for(auto s:sem)if(s)f(device,s,nullptr);
      if(fence)if(auto f=(PFN_vkDestroyFence)gd(device,"vkDestroyFence"))f(device,fence,nullptr);
      if(pool)if(auto f=(PFN_vkDestroyCommandPool)gd(device,"vkDestroyCommandPool"))f(device,pool,nullptr);
      if(image)if(auto f=(PFN_vkDestroyImage)gd(device,"vkDestroyImage"))f(device,image,nullptr);
      if(native_image)if(auto f=(PFN_vkDestroyImage)gd(device,"vkDestroyImage"))f(device,native_image,nullptr);
      if(native_memory)if(auto f=(PFN_vkFreeMemory)gd(device,"vkFreeMemory"))f(device,native_memory,nullptr);
      if(readback_image)if(auto f=(PFN_vkDestroyImage)gd(device,"vkDestroyImage"))f(device,readback_image,nullptr);
      if(readback_memory)if(auto f=(PFN_vkFreeMemory)gd(device,"vkFreeMemory"))f(device,readback_memory,nullptr);
      if(auto f=(PFN_vkDestroyDevice)gd(device,"vkDestroyDevice"))f(device,nullptr);
    }
    if(instance)if(auto f=(PFN_vkDestroyInstance)gi(instance,"vkDestroyInstance"))f(instance,nullptr);
    if(loader)dlclose(loader);
  }
};

#define LOAD(name, lookup) auto name=(PFN_##name)(lookup); if(!name){ printf("FAIL: missing %s\n",#name); return 1; }
#define GLOBAL(name) LOAD(name,v.gi(VK_NULL_HANDLE,#name))
#define INSTANCE(name) LOAD(name,v.gi(v.instance,#name))
#define DEVICE(name) LOAD(name,v.gd(v.device,#name))
#define TRY(step, ...) if(!vk_ok(step,__VA_ARGS__))return 1

static int run(){
  puts("Venus guest smoke; this test does not present a frame");
  bool drm=probe_drm();
  if(!drm)puts("DRM did not satisfy the pinned Mesa Venus preconditions; trying the guest loader for diagnostics");
  printf("Venus ICD file: %s\n",access("/vendor/lib64/passthrough/vulkan.venus.so",R_OK)?strerror(errno):"readable");

  ScreenBuffer screen;
  NativeBuffer native;
  Vulkan v;
  v.loader=dlopen("libvulkan.so",RTLD_NOW|RTLD_LOCAL);
  if(!v.loader)v.loader=dlopen("/system/lib64/ndk/libvulkan.so",RTLD_NOW|RTLD_LOCAL);
  if(!v.loader){ printf("FAIL: guest Vulkan loader: %s\n",dlerror()); return 1; }
  v.gi=(PFN_vkGetInstanceProcAddr)dlsym(v.loader,"vkGetInstanceProcAddr");
  if(!v.gi){ puts("FAIL: Vulkan loader has no vkGetInstanceProcAddr"); return 1; }
  GLOBAL(vkCreateInstance);
  VkApplicationInfo app={VK_STRUCTURE_TYPE_APPLICATION_INFO,nullptr,"Droidmony Venus smoke",1,nullptr,0,VK_API_VERSION_1_3};
  VkInstanceCreateInfo ci={VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,nullptr,0,&app};
  puts("Creating Vulkan instance through the HarmonyOS loader");
  TRY("vkCreateInstance",vkCreateInstance(&ci,nullptr,&v.instance));
  INSTANCE(vkEnumeratePhysicalDevices);
  INSTANCE(vkGetPhysicalDeviceProperties2);
  VkPhysicalDevice devices[16]={},physical=VK_NULL_HANDLE;
  u32 n=16; VkResult r=vkEnumeratePhysicalDevices(v.instance,&n,devices);
  if(r!=VK_SUCCESS&&r!=VK_INCOMPLETE){ vk_ok("vkEnumeratePhysicalDevices",r); return 1; }
  printf("Physical devices: %u\n",n);
  for(u32 i=0;i<n;i++){
    VkPhysicalDeviceDriverProperties driver={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 props={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,&driver};
    vkGetPhysicalDeviceProperties2(devices[i],&props); u32 api=props.properties.apiVersion;
    printf("GPU %u: %s; driver=%s id=%d API=%u.%u.%u\n",i,props.properties.deviceName,driver.driverName,driver.driverID,VK_API_VERSION_MAJOR(api),VK_API_VERSION_MINOR(api),VK_API_VERSION_PATCH(api));
    if(!physical&&driver.driverID==VK_DRIVER_ID_MESA_VENUS)physical=devices[i];
  }
  if(!physical){ puts("FAIL: HarmonyOS loader enumerated no Mesa Venus device"); return 1; }

  INSTANCE(vkEnumerateDeviceExtensionProperties);
  n=0; TRY("extension count",vkEnumerateDeviceExtensionProperties(physical,nullptr,&n,nullptr));
  auto*e=(VkExtensionProperties*)calloc(n?n:1,sizeof(VkExtensionProperties));
  if(!e){ puts("FAIL: out of memory enumerating device extensions"); return 1; }
  r=vkEnumerateDeviceExtensionProperties(physical,nullptr,&n,e);
  if(!vk_ok("extension names",r)){ free(e); return 1; }
  // RenderService requests external_memory. It is not interchangeable with native_buffer.
  const char*const required[]={"VK_OHOS_native_buffer","VK_OHOS_external_memory","VK_KHR_external_memory_fd","VK_EXT_external_memory_dma_buf","VK_EXT_image_drm_format_modifier","VK_KHR_external_semaphore_fd","VK_KHR_external_fence_fd","VK_EXT_queue_family_foreign"};
  auto extension=[&](const char*name){ bool found=false; for(u32 i=0;i<n;i++)found|=!strcmp(name,e[i].extensionName); printf("%s: %s\n",name,found?"yes":"no"); return found; };
  bool supported=true;
  for(auto name:required)supported&=extension(name);
  bool push=extension("VK_KHR_push_descriptor");
  free(e);
  if(!supported){ puts("FAIL: a required display-buffer extension is absent"); return 1; }
  INSTANCE(vkGetPhysicalDeviceImageFormatProperties2);
  bool dma=probe_rgba(physical,vkGetPhysicalDeviceImageFormatProperties2,false);
  bool ohos=probe_rgba(physical,vkGetPhysicalDeviceImageFormatProperties2,true);
  if(!dma||!ohos)return 1;

  INSTANCE(vkGetPhysicalDeviceExternalSemaphoreProperties);
  VkPhysicalDeviceExternalSemaphoreInfo si={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,nullptr,VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
  VkExternalSemaphoreProperties sp={VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
  vkGetPhysicalDeviceExternalSemaphoreProperties(physical,&si,&sp);
  printf("SYNC_FD semaphore features: %#x, compatible=%#x\n",sp.externalSemaphoreFeatures,sp.compatibleHandleTypes);
  constexpr auto sem_features=VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT|VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT;
  INSTANCE(vkGetPhysicalDeviceExternalFenceProperties);
  VkPhysicalDeviceExternalFenceInfo fi={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_FENCE_INFO,nullptr,VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT};
  VkExternalFenceProperties fp={VK_STRUCTURE_TYPE_EXTERNAL_FENCE_PROPERTIES};
  vkGetPhysicalDeviceExternalFenceProperties(physical,&fi,&fp);
  printf("SYNC_FD fence features: %#x, compatible=%#x\n",fp.externalFenceFeatures,fp.compatibleHandleTypes);
  if((sp.externalSemaphoreFeatures&sem_features)!=sem_features||!(fp.externalFenceFeatures&VK_EXTERNAL_FENCE_FEATURE_IMPORTABLE_BIT)||!(sp.compatibleHandleTypes&si.handleType)||!(fp.compatibleHandleTypes&fi.handleType)){
    puts("FAIL: guest lacks SYNC_FD semaphore import/export or fence import"); return 1;
  }

  INSTANCE(vkGetPhysicalDeviceQueueFamilyProperties);
  VkQueueFamilyProperties families[32]={}; n=32; vkGetPhysicalDeviceQueueFamilyProperties(physical,&n,families);
  u32 family=0; while(family<n&&(!families[family].queueCount||!(families[family].queueFlags&VK_QUEUE_GRAPHICS_BIT)))++family;
  if(family==n){ puts("FAIL: no graphics queue family"); return 1; }
  float priority=1;
  VkDeviceQueueCreateInfo queue_ci={VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,nullptr,0,family,1,&priority};
  const char*device_exts[sizeof required/sizeof *required+1]; u32 device_ext_count=0;
  for(auto name:required)device_exts[device_ext_count++]=name;
  if(push)device_exts[device_ext_count++]="VK_KHR_push_descriptor";
  VkDeviceCreateInfo device_ci={VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,nullptr,0,1,&queue_ci,0,nullptr,device_ext_count,device_exts};
  INSTANCE(vkCreateDevice);
  LOAD(vkGetDeviceProcAddr,v.gi(v.instance,"vkGetDeviceProcAddr")); v.gd=vkGetDeviceProcAddr;
  printf("Creating Vulkan device; graphics queue family=%u\n",family);
  TRY("vkCreateDevice",vkCreateDevice(physical,&device_ci,nullptr,&v.device));
  auto acquire=(AcquireImageOHOS)v.gd(v.device,"vkAcquireImageOHOS");
  auto release=(ReleaseImageOHOS)v.gd(v.device,"vkQueueSignalReleaseImageOHOS");
  const bool native_sync=acquire&&release;
  printf("OHOS loader device commands: acquire=%s release=%s\n",acquire?"yes":"no",release?"yes":"no");
  if(!native_sync)puts("Only the underlying KHR sync path can be tested through this loader");
  DEVICE(vkGetDeviceQueue); DEVICE(vkQueueSubmit); DEVICE(vkCreateFence); DEVICE(vkWaitForFences); DEVICE(vkResetFences);
  VkQueue queue=VK_NULL_HANDLE; vkGetDeviceQueue(v.device,family,0,&queue);
  if(!queue){ puts("FAIL: vkGetDeviceQueue returned no queue"); return 1; }
  VkFenceCreateInfo fence_ci={VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  TRY("vkCreateFence",vkCreateFence(v.device,&fence_ci,nullptr,&v.fence));
  VkSubmitInfo empty={VK_STRUCTURE_TYPE_SUBMIT_INFO};
  puts("Submitting an empty batch");
  TRY("vkQueueSubmit(empty)",vkQueueSubmit(queue,1,&empty,v.fence));
  v.pending=true;
  TRY("vkWaitForFences(empty)",vkWaitForFences(v.device,1,&v.fence,VK_TRUE,2000000000ull));
  v.pending=false;
  TRY("vkResetFences",vkResetFences(v.device,1,&v.fence));

  puts("Requesting an Android AHardwareBuffer through the guest allocator socket");
  screen.fd=screen_alloc(width,height,format,usage,stride,stride*height);
  if(screen.fd<0){ puts("FAIL: Android allocator returned no fd; check mshscreen for allocation/stride errors"); return 1; }
  off_t size=lseek(screen.fd,0,SEEK_END);
  printf("Screen dma-buf: fd=%d size=%lld stride=%u\n",screen.fd,(long long)size,stride);
  if(size<(off_t)(stride*height)){ puts("FAIL: screen dma-buf is too small or cannot be sized"); return 1; }
  DEVICE(vkGetMemoryFdPropertiesKHR);
  VkMemoryFdPropertiesKHR fd_props={VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
  TRY("vkGetMemoryFdPropertiesKHR(DMA_BUF)",vkGetMemoryFdPropertiesKHR(v.device,VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,screen.fd,&fd_props));
  printf("dma-buf memoryTypeBits=0x%x\n",fd_props.memoryTypeBits);
  if(!fd_props.memoryTypeBits){ puts("FAIL: no memory type can import the Android buffer"); return 1; }

  // The legacy, private OHOS native-buffer structure matched by drivers/vulkan/icd.cc.
  BufferHandle buffer={screen.fd,width,stride,height,(int)(stride*height),format,usage};
  struct { VkStructureType sType; const void*pNext; BufferHandle*handle; } native_buffer={(VkStructureType)1000453001,nullptr,&buffer};
  VkImageCreateInfo image_ci={VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,&native_buffer,0,VK_IMAGE_TYPE_2D,rgba,{width,height,1},1,1,VK_SAMPLE_COUNT_1_BIT,VK_IMAGE_TILING_OPTIMAL,image_usage,VK_SHARING_MODE_EXCLUSIVE};
  DEVICE(vkCreateImage); DEVICE(vkCreateCommandPool); DEVICE(vkAllocateCommandBuffers); DEVICE(vkBeginCommandBuffer); DEVICE(vkCmdPipelineBarrier); DEVICE(vkCmdClearColorImage); DEVICE(vkEndCommandBuffer);
  puts("Creating an image from the Android fd through the OHOS native-buffer bridge");
  TRY("vkCreateImage(OHOS native buffer)",vkCreateImage(v.device,&image_ci,nullptr,&v.image));
  DEVICE(vkGetImageSubresourceLayout);
  VkImageSubresource plane={VK_IMAGE_ASPECT_COLOR_BIT,0,0};
  VkSubresourceLayout layout={}; vkGetImageSubresourceLayout(v.device,v.image,&plane,&layout);
  printf("Venus linear shadow image: rowPitch=%llu, offset=%llu, size=%llu\n",(unsigned long long)layout.rowPitch,(unsigned long long)layout.offset,(unsigned long long)layout.size);
  const u64 used=(u64)(height-1)*layout.rowPitch+(u64)width*4;
  if(layout.rowPitch<(u64)width*4||layout.size<used){ puts("FAIL: linear shadow image layout is too small for RGBA8"); return 1; }
  VkCommandPoolCreateInfo pool_ci={VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,nullptr,0,family};
  TRY("vkCreateCommandPool",vkCreateCommandPool(v.device,&pool_ci,nullptr,&v.pool));
  VkCommandBufferAllocateInfo cb_ai={VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,nullptr,v.pool,VK_COMMAND_BUFFER_LEVEL_PRIMARY,1};
  VkCommandBuffer cb=VK_NULL_HANDLE;
  TRY("vkAllocateCommandBuffers",vkAllocateCommandBuffers(v.device,&cb_ai,&cb));
  VkCommandBufferBeginInfo begin={VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,nullptr,VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
  TRY("vkBeginCommandBuffer",vkBeginCommandBuffer(cb,&begin));
  VkImageSubresourceRange range={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
  // Fresh, externally allocated image: acquire ownership and discard its unknown contents.
  VkImageMemoryBarrier barrier={VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,nullptr,0,VK_ACCESS_TRANSFER_WRITE_BIT,VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_QUEUE_FAMILY_FOREIGN_EXT,family,v.image,range};
  vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&barrier);
  VkClearColorValue color={{1,0,0,1}}; vkCmdClearColorImage(cb,v.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,&color,1,&range);
  // General layout and foreign ownership are the handoff contract for this non-WSI image.
  barrier={VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,nullptr,VK_ACCESS_TRANSFER_WRITE_BIT,0,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL,family,VK_QUEUE_FAMILY_FOREIGN_EXT,v.image,range};
  vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,0,0,nullptr,0,nullptr,1,&barrier);
  TRY("vkEndCommandBuffer",vkEndCommandBuffer(cb));

  DEVICE(vkCreateSemaphore); DEVICE(vkGetSemaphoreFdKHR); DEVICE(vkQueueWaitIdle);
  VkExportSemaphoreCreateInfo export_ci={VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,nullptr,VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
  VkSemaphoreCreateInfo sem_ci={VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,&export_ci};
  TRY("vkCreateSemaphore(producer export)",vkCreateSemaphore(v.device,&sem_ci,nullptr,&v.sem[0]));
  sem_ci.pNext=nullptr;
  TRY("vkCreateSemaphore(acquire wait)",vkCreateSemaphore(v.device,&sem_ci,nullptr,&v.sem[1]));
  sem_ci.pNext=native_sync?nullptr:&export_ci;
  TRY("vkCreateSemaphore(clear complete)",vkCreateSemaphore(v.device,&sem_ci,nullptr,&v.sem[2]));
  // The spare buffer has no Android producer. Export a real GPU-backed sync_file as an acquire fixture.
  VkSubmitInfo producer={VK_STRUCTURE_TYPE_SUBMIT_INFO,nullptr,0,nullptr,nullptr,0,nullptr,1,&v.sem[0]};
  TRY("vkQueueSubmit(acquire fixture)",vkQueueSubmit(queue,1,&producer,VK_NULL_HANDLE));
  v.pending=true;
  SyncFd incoming;
  VkSemaphoreGetFdInfoKHR get={VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,nullptr,v.sem[0],VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
  TRY("vkGetSemaphoreFdKHR(acquire fixture)",vkGetSemaphoreFdKHR(v.device,&get,&incoming.fd));
  if(!sync_file(incoming.fd,"acquire fixture"))return 1;
  const bool real_acquire=incoming.fd>=0;
  if(native_sync){
    TRY("vkAcquireImageOHOS",acquire(v.device,v.image,incoming.take(),v.sem[1],VK_NULL_HANDLE));
  } else {
    DEVICE(vkImportSemaphoreFdKHR);
    VkImportSemaphoreFdInfoKHR import={VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,nullptr,v.sem[1],VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,incoming.fd};
    TRY("vkImportSemaphoreFdKHR(acquire fallback)",vkImportSemaphoreFdKHR(v.device,&import));
    incoming.take(); // Successful import transferred ownership of the fd.
  }
  VkPipelineStageFlags stage=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
  VkSubmitInfo submit={VK_STRUCTURE_TYPE_SUBMIT_INFO,nullptr,1,&v.sem[1],&stage,1,&cb,1,&v.sem[2]};
  puts("Submitting acquire -> GPU clear -> release to the foreign queue family");
  TRY("vkQueueSubmit(clear)",vkQueueSubmit(queue,1,&submit,v.fence));
  SyncFd outgoing;
  if(native_sync){
    TRY("vkQueueSignalReleaseImageOHOS",release(queue,1,&v.sem[2],v.image,&outgoing.fd));
  } else {
    get.semaphore=v.sem[2];
    TRY("vkGetSemaphoreFdKHR(release fallback)",vkGetSemaphoreFdKHR(v.device,&get,&outgoing.fd));
  }
  const bool real_release=outgoing.fd>=0;
  if(!sync_file(outgoing.fd,"release fence")||!wait_release_fd(outgoing.fd)){ puts("FAIL: release sync_file did not signal"); return 1; }
  TRY("vkWaitForFences(clear)",vkWaitForFences(v.device,1,&v.fence,VK_TRUE,2000000000ull));
  TRY("vkQueueWaitIdle(release)",vkQueueWaitIdle(queue));
  v.pending=false;
  const u8 red[]={255,0,0,255};
  if(!readback(screen.fd,red,"screen GPU clear")||!drm)return 1;
  const bool first_frame_complete=native_sync&&real_acquire&&real_release;

  puts("Allocating a real OH_NativeBuffer for cached-shadow refresh coverage");
  if(!native.open()||!native.allocate())return 1;
  DEVICE(vkGetImageMemoryRequirements);
  DEVICE(vkAllocateMemory);
  DEVICE(vkBindImageMemory);
  DEVICE(vkMapMemory);
  DEVICE(vkUnmapMemory);
  DEVICE(vkFlushMappedMemoryRanges);
  DEVICE(vkInvalidateMappedMemoryRanges);
  DEVICE(vkCmdCopyImage);
  INSTANCE(vkGetPhysicalDeviceMemoryProperties);
  VkPhysicalDeviceMemoryProperties memory_props={};
  vkGetPhysicalDeviceMemoryProperties(physical,&memory_props);

  VkExternalMemoryImageCreateInfo native_external={VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
    nullptr,VK_EXTERNAL_MEMORY_HANDLE_TYPE_OH_NATIVE_BUFFER_BIT_OHOS};
  VkImageCreateInfo native_ci={VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,&native_external,0,
    VK_IMAGE_TYPE_2D,rgba,{width,height,1},1,1,VK_SAMPLE_COUNT_1_BIT,
    VK_IMAGE_TILING_OPTIMAL,image_usage,VK_SHARING_MODE_EXCLUSIVE,0,nullptr,
    VK_IMAGE_LAYOUT_UNDEFINED};
  TRY("vkCreateImage(OH_NativeBuffer refresh)",vkCreateImage(v.device,&native_ci,nullptr,&v.native_image));
  VkMemoryRequirements native_need={};
  vkGetImageMemoryRequirements(v.device,v.native_image,&native_need);
  if(!native_need.memoryTypeBits){ puts("FAIL: refresh image has no memory types"); return 1; }
  u32 native_type=32;
  for(u32 i=0;i<memory_props.memoryTypeCount;i++)if(native_need.memoryTypeBits&(1u<<i)){
    const VkMemoryPropertyFlags flags=memory_props.memoryTypes[i].propertyFlags;
    if(!(flags&(VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT|VK_MEMORY_PROPERTY_PROTECTED_BIT))&&
       (flags&(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT|VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))==
         (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT|VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)){
      native_type=i; break;
    }
  }
  if(native_type==32)native_type=(u32)__builtin_ctz(native_need.memoryTypeBits);
  VkMemoryDedicatedAllocateInfo native_dedicated={VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
    nullptr,v.native_image,VK_NULL_HANDLE};
  VkImportNativeBufferInfoOHOS native_import={VK_STRUCTURE_TYPE_IMPORT_NATIVE_BUFFER_INFO_OHOS,
    &native_dedicated,native.buffer};
  VkMemoryAllocateInfo native_allocate={VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
    &native_import,native_need.size,native_type};
  TRY("vkAllocateMemory(OH_NativeBuffer import)",
    vkAllocateMemory(v.device,&native_allocate,nullptr,&v.native_memory));
  TRY("vkBindImageMemory(OH_NativeBuffer shadow)",
    vkBindImageMemory(v.device,v.native_image,v.native_memory,0));

  // A host-visible destination makes the GPU copy an independent check of the
  // cached shadow, rather than rereading the dma-buf that the CPU just wrote.
  VkImageCreateInfo read_ci={VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,nullptr,0,
    VK_IMAGE_TYPE_2D,rgba,{width,height,1},1,1,VK_SAMPLE_COUNT_1_BIT,
    VK_IMAGE_TILING_LINEAR,VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    VK_SHARING_MODE_EXCLUSIVE,0,nullptr,VK_IMAGE_LAYOUT_PREINITIALIZED};
  TRY("vkCreateImage(host-visible refresh readback)",vkCreateImage(v.device,&read_ci,nullptr,&v.readback_image));
  VkMemoryRequirements read_need={};
  vkGetImageMemoryRequirements(v.device,v.readback_image,&read_need);
  if(!read_need.memoryTypeBits){ puts("FAIL: refresh readback image has no memory types"); return 1; }
  u32 read_type=32,read_score=0;
  for(u32 i=0;i<memory_props.memoryTypeCount;i++){
    if(!(read_need.memoryTypeBits&(1u<<i)))continue;
    const VkMemoryPropertyFlags flags=memory_props.memoryTypes[i].propertyFlags;
    if((flags&(VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT|VK_MEMORY_PROPERTY_PROTECTED_BIT))||
       !(flags&VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))continue;
    const u32 score=1u+((flags&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)?2u:0u)+
      ((flags&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)?4u:0u);
    if(score>read_score){ read_score=score; read_type=i; }
  }
  if(read_type==32){ puts("FAIL: no host-visible memory type for refresh readback image"); return 1; }
  VkMemoryAllocateInfo read_allocate={VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,nullptr,read_need.size,read_type};
  TRY("vkAllocateMemory(refresh readback)",vkAllocateMemory(v.device,&read_allocate,nullptr,&v.readback_memory));
  TRY("vkBindImageMemory(refresh readback)",vkBindImageMemory(v.device,v.readback_image,v.readback_memory,0));
  VkImageSubresource read_plane={VK_IMAGE_ASPECT_COLOR_BIT,0,0};
  VkSubresourceLayout read_layout={};
  vkGetImageSubresourceLayout(v.device,v.readback_image,&read_plane,&read_layout);
  const u64 read_used=(u64)(height-1)*read_layout.rowPitch+(u64)width*4;
  printf("Refresh readback image: rowPitch=%llu offset=%llu size=%llu\n",
    (unsigned long long)read_layout.rowPitch,(unsigned long long)read_layout.offset,
    (unsigned long long)read_layout.size);
  if(read_layout.rowPitch<(u64)width*4||read_layout.size<read_used||
     read_layout.offset+read_used>read_need.size){
    puts("FAIL: refresh readback image layout is too small for RGBA8"); return 1;
  }
  void*read_map=nullptr;
  TRY("vkMapMemory(refresh readback sentinel)",
    vkMapMemory(v.device,v.readback_memory,0,VK_WHOLE_SIZE,0,&read_map));
  memset(read_map,0x5a,(size_t)read_need.size);
  VkMappedMemoryRange mapped_range={VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,nullptr,
    v.readback_memory,0,VK_WHOLE_SIZE};
  VkResult read_flush=vkFlushMappedMemoryRanges(v.device,1,&mapped_range);
  vkUnmapMemory(v.device,v.readback_memory);
  if(!vk_ok("vkFlushMappedMemoryRanges(refresh sentinel)",read_flush))return 1;

  // First use leaves the cached shadow red and clears its pending bit.
  VkCommandBufferAllocateInfo clear_ai={VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
    nullptr,v.pool,VK_COMMAND_BUFFER_LEVEL_PRIMARY,1};
  VkCommandBuffer clear_cb=VK_NULL_HANDLE;
  TRY("vkAllocateCommandBuffers(refresh clear)",vkAllocateCommandBuffers(v.device,&clear_ai,&clear_cb));
  TRY("vkBeginCommandBuffer(refresh clear)",vkBeginCommandBuffer(clear_cb,&begin));
  VkImageSubresourceRange refresh_range={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
  VkImageMemoryBarrier refresh_barrier={VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,nullptr,
    0,VK_ACCESS_TRANSFER_WRITE_BIT,VK_IMAGE_LAYOUT_UNDEFINED,
    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_QUEUE_FAMILY_FOREIGN_EXT,family,
    v.native_image,refresh_range};
  vkCmdPipelineBarrier(clear_cb,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
    VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&refresh_barrier);
  VkClearColorValue clear_red={{1,0,0,1}};
  vkCmdClearColorImage(clear_cb,v.native_image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
    &clear_red,1,&refresh_range);
  refresh_barrier={VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,nullptr,
    VK_ACCESS_TRANSFER_WRITE_BIT,0,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
    VK_IMAGE_LAYOUT_GENERAL,family,VK_QUEUE_FAMILY_FOREIGN_EXT,
    v.native_image,refresh_range};
  vkCmdPipelineBarrier(clear_cb,VK_PIPELINE_STAGE_TRANSFER_BIT,
    VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,0,0,nullptr,0,nullptr,1,&refresh_barrier);
  TRY("vkEndCommandBuffer(refresh clear)",vkEndCommandBuffer(clear_cb));
  TRY("vkResetFences(refresh clear)",vkResetFences(v.device,1,&v.fence));
  VkSubmitInfo clear_submit={VK_STRUCTURE_TYPE_SUBMIT_INFO,nullptr,0,nullptr,nullptr,1,&clear_cb,0,nullptr};
  TRY("vkQueueSubmit(refresh clear)",vkQueueSubmit(queue,1,&clear_submit,v.fence));
  v.pending=true;
  TRY("vkWaitForFences(refresh clear)",vkWaitForFences(v.device,1,&v.fence,VK_TRUE,2000000000ull));
  TRY("vkQueueWaitIdle(refresh clear)",vkQueueWaitIdle(queue));
  v.pending=false;

  const u8 green[]={0,255,0,255};
  if(!native.write(green,"second frame"))return 1;
  auto get_properties=(PFN_vkGetNativeBufferPropertiesOHOS)v.gd(v.device,"vkGetNativeBufferPropertiesOHOS");
  if(!get_properties){ puts("FAIL: vkGetNativeBufferPropertiesOHOS is unavailable"); return 1; }
  VkDeviceSize expected_size=0;
  u32 expected_types=0,expected_features=0;
  VkFormat expected_format=VK_FORMAT_UNDEFINED;
  const u64 query_start=now();
  for(u32 i=0;i<16;i++){
    VkNativeBufferFormatPropertiesOHOS format_props={};
    format_props.sType=VK_STRUCTURE_TYPE_NATIVE_BUFFER_FORMAT_PROPERTIES_OHOS;
    VkNativeBufferPropertiesOHOS props={VK_STRUCTURE_TYPE_NATIVE_BUFFER_PROPERTIES_OHOS,&format_props};
    VkResult qr=get_properties(v.device,native.buffer,&props);
    if(!vk_ok("vkGetNativeBufferPropertiesOHOS(refresh)",qr))return 1;
    if(props.allocationSize<(VkDeviceSize)native.handle->size||!props.memoryTypeBits||
       format_props.format!=rgba||
       format_props.externalFormat||!(format_props.formatFeatures&VK_FORMAT_FEATURE_TRANSFER_SRC_BIT)){
      printf("FAIL: refresh property query returned size=%llu types=%#x format=%d external=%llu features=%#x\n",
        (unsigned long long)props.allocationSize,props.memoryTypeBits,
        (int)format_props.format,(unsigned long long)format_props.externalFormat,
        format_props.formatFeatures);
      return 1;
    }
    if(!i){
      expected_size=props.allocationSize; expected_types=props.memoryTypeBits;
      expected_format=format_props.format; expected_features=format_props.formatFeatures;
    }else if(props.allocationSize!=expected_size||props.memoryTypeBits!=expected_types||
             format_props.format!=expected_format||format_props.externalFormat||
             format_props.formatFeatures!=expected_features){
      puts("FAIL: repeated vkGetNativeBufferPropertiesOHOS results changed"); return 1;
    }
  }
  printf("vkGetNativeBufferPropertiesOHOS: 16 stable queries in %llu ms (size=%llu types=%#x)\n",
    (unsigned long long)((now()-query_start)/1000000),
    (unsigned long long)expected_size,expected_types);

  // No vkAcquireImageOHOS here: the property query must invalidate the cached
  // shadow, and the next submit must upload the CPU-written second frame.
  VkCommandBuffer copy_cb=VK_NULL_HANDLE;
  TRY("vkAllocateCommandBuffers(refresh copy)",vkAllocateCommandBuffers(v.device,&clear_ai,&copy_cb));
  TRY("vkBeginCommandBuffer(refresh copy)",vkBeginCommandBuffer(copy_cb,&begin));
  refresh_barrier={VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,nullptr,0,
    VK_ACCESS_TRANSFER_READ_BIT,VK_IMAGE_LAYOUT_GENERAL,
    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_QUEUE_FAMILY_FOREIGN_EXT,family,
    v.native_image,refresh_range};
  vkCmdPipelineBarrier(copy_cb,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
    VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&refresh_barrier);
  refresh_barrier={VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,nullptr,
    VK_ACCESS_HOST_WRITE_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,
    VK_IMAGE_LAYOUT_PREINITIALIZED,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
    family,family,v.readback_image,refresh_range};
  vkCmdPipelineBarrier(copy_cb,VK_PIPELINE_STAGE_HOST_BIT,
    VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&refresh_barrier);
  VkImageCopy copy_region={{VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},{0,0,0},
    {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},{0,0,0},{width,height,1}};
  vkCmdCopyImage(copy_cb,v.native_image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
    v.readback_image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&copy_region);
  refresh_barrier={VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,nullptr,
    VK_ACCESS_TRANSFER_READ_BIT,0,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
    VK_IMAGE_LAYOUT_GENERAL,family,VK_QUEUE_FAMILY_FOREIGN_EXT,
    v.native_image,refresh_range};
  vkCmdPipelineBarrier(copy_cb,VK_PIPELINE_STAGE_TRANSFER_BIT,
    VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,0,0,nullptr,0,nullptr,1,&refresh_barrier);
  refresh_barrier={VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,nullptr,
    VK_ACCESS_TRANSFER_WRITE_BIT,VK_ACCESS_HOST_READ_BIT,
    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL,
    family,family,v.readback_image,refresh_range};
  vkCmdPipelineBarrier(copy_cb,VK_PIPELINE_STAGE_TRANSFER_BIT,
    VK_PIPELINE_STAGE_HOST_BIT,0,0,nullptr,0,nullptr,1,&refresh_barrier);
  TRY("vkEndCommandBuffer(refresh copy)",vkEndCommandBuffer(copy_cb));
  TRY("vkResetFences(refresh copy)",vkResetFences(v.device,1,&v.fence));
  VkSubmitInfo copy_submit={VK_STRUCTURE_TYPE_SUBMIT_INFO,nullptr,0,nullptr,nullptr,1,&copy_cb,0,nullptr};
  TRY("vkQueueSubmit(refresh copy)",vkQueueSubmit(queue,1,&copy_submit,v.fence));
  v.pending=true;
  TRY("vkWaitForFences(refresh copy)",vkWaitForFences(v.device,1,&v.fence,VK_TRUE,2000000000ull));
  TRY("vkQueueWaitIdle(refresh copy)",vkQueueWaitIdle(queue));
  v.pending=false;

  read_map=nullptr;
  TRY("vkMapMemory(refresh readback)",vkMapMemory(v.device,v.readback_memory,0,VK_WHOLE_SIZE,0,&read_map));
  VkResult read_invalidate=vkInvalidateMappedMemoryRanges(v.device,1,&mapped_range);
  const bool refreshed=!read_invalidate&&pixels_match((const u8*)read_map+read_layout.offset,
    read_layout.rowPitch,green,"Vulkan GPU copy after property query");
  vkUnmapMemory(v.device,v.readback_memory);
  if(!vk_ok("vkInvalidateMappedMemoryRanges(refresh readback)",read_invalidate))return 1;
  if(!refreshed)return 1;
  puts("PASS: property query refreshed the cached Venus shadow without vkAcquireImageOHOS");
  if(!first_frame_complete)return 2;
  return 0;
}

int main(){
  setvbuf(stdout,nullptr,_IONBF,0);
  signal(SIGALRM,timeout); alarm(18); // Main.command() has a 20-second limit.
  setenv("VK_LOADER_DEBUG","error,warn,driver",0);
  setenv("VN_DEBUG","init",0);
  int r=run(); alarm(0);
  if(r==0)puts("PASS: guest Venus imported a screen buffer, completed the OHOS sync_file/GPU handoff, and refreshed a cached native-buffer shadow from a property query; presentation not tested");
  if(r==2)puts("INCOMPLETE: cached property-query refresh passed, but either an OHOS command or a real acquire/release sync_file was unavailable; presentation not tested");
  return r;
}
