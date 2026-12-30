// What Android's own driver sets on an Adreno 740, for the driver HarmonyOS draws with (Mesa's Turnip).
// Register b602 (TPL1_DBG_ECO_CNTL1) belongs to the whole GPU, not to one program. Its bit 18 says how compressed pictures are read, and Android's drivers for the 740 differ: some set it, some do not.
// If the two drivers disagree, a compressed picture is read the wrong way whenever the other one drew last: blocks go missing for single frames. The kernel does not let a program read the register,
// so this lets Android's driver draw one point and looks into the commands it wrote for that.
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <jni.h>
#include <drm/drm.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/system_properties.h>
#include <sys/uio.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
typedef uint32_t u32; typedef uint64_t u64;
enum{ REG=0xb602,BIT=1u<<18,PART=1<<16 };
static u32 odd(u32 v){ return ~__builtin_popcount(v)&1; } // the check bit of a command's head
// The commands name a register in one of two ways: in a list of pairs of register and value, or in a head (type 4) with the first register and how many values follow
static void look(const u32*m,size_t n,int&with,int&without){ for(size_t i=0;i+1<n;i++){ u32 h=m[i],k=0; if(h==REG)k=1; else if(h>>28==4){ u32 c=h&0x7f,r=h>>8&0x3ffff; if(r<=REG&&REG<r+c&&(h>>7&1)==odd(c)&&(h>>27&1)==odd(r))k=1+REG-r; } if(k&&i+k<n&&!(m[i+k]>>24))++(m[i+k]&BIT?with:without); } }
// the memory the GPU and this process share. Read through the kernel: other threads may give a part of it back at any moment
static int written(){ FILE*f=fopen("/proc/self/maps","re"); if(!f)return -1; static u32 b[PART/4]; char l[512]; int with=0,without=0;
  while(fgets(l,sizeof l,f)){ u64 a,e; char p[8]; if(!strstr(l,"/dev/kgsl-3d0")||sscanf(l,"%lx-%lx %7s",&a,&e,p)!=3||p[0]!='r')continue; if(e-a>16<<20)continue; /* pictures, not commands */
    for(;a<e;a+=PART){ iovec to={b,PART},from={(void*)a,e-a<PART?e-a:(size_t)PART}; ssize_t r=process_vm_readv(getpid(),&to,1,&from,1,0); if(r>0)look(b,r/4,with,without); } }
  fclose(f); return with>without?1:without?0:-1; }
// 1: Android's driver sets the bit, 0: it does not, -1: another GPU, or not known. The display is the one Android's own drawing uses, so it is not closed
extern "C" JNIEXPORT jint JNICALL Java_moe_n4tsu_ash_Gpu_hint(JNIEnv*,jclass){ EGLDisplay d=eglGetDisplay(EGL_DEFAULT_DISPLAY); if(!eglInitialize(d,nullptr,nullptr))return -1;
  EGLConfig c; EGLint n=0; const EGLint want[]={EGL_SURFACE_TYPE,EGL_PBUFFER_BIT,EGL_RENDERABLE_TYPE,EGL_OPENGL_ES2_BIT,EGL_NONE},size[]={EGL_WIDTH,16,EGL_HEIGHT,16,EGL_NONE},two[]={EGL_CONTEXT_CLIENT_VERSION,2,EGL_NONE}; if(!eglChooseConfig(d,want,&c,1,&n)||!n)return -1;
  EGLSurface s=eglCreatePbufferSurface(d,c,size); EGLContext x=eglCreateContext(d,c,EGL_NO_CONTEXT,two); int r=-1;
  if(s&&x&&eglMakeCurrent(d,s,s,x)){ const char*g=(const char*)glGetString(GL_RENDERER); if(g&&strstr(g,"Adreno")&&strstr(g,"740")){ glClearColor(1,0,0,1); glClear(GL_COLOR_BUFFER_BIT); u32 p; glReadPixels(0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,&p); r=written(); } eglMakeCurrent(d,EGL_NO_SURFACE,EGL_NO_SURFACE,EGL_NO_CONTEXT); }
  if(x)eglDestroyContext(d,x); if(s)eglDestroySurface(d,s); eglReleaseThread(); return r; }

extern "C" JNIEXPORT jstring JNICALL Java_moe_n4tsu_ash_Gpu_vulkanHardware(JNIEnv* env,jclass){ char name[PROP_VALUE_MAX]={}; __system_property_get("ro.hardware.vulkan",name); return env->NewStringUTF(name); }

// Probe from the app's SELinux domain, which need not have the same access as adb shell.
extern "C" JNIEXPORT jstring JNICALL Java_moe_n4tsu_ash_Gpu_virtioRenderNode(JNIEnv* env,jclass){
  const char*path="/dev/dri/renderD128"; char error[192]; int fd=open(path,O_RDWR|O_CLOEXEC);
  if(fd<0){ snprintf(error,sizeof error,"open %s: %s",path,strerror(errno)); return env->NewStringUTF(error); }
  char name[64]={}; drm_version version={}; version.name=name; version.name_len=sizeof name-1;
  int r=ioctl(fd,DRM_IOCTL_VERSION,&version),e=errno; close(fd);
  if(r<0)snprintf(error,sizeof error,"DRM_IOCTL_VERSION on %s: %s",path,strerror(e));
  else if(strcmp(name,"virtio_gpu"))snprintf(error,sizeof error,"%s: DRM driver %s is not virtio_gpu",path,name[0]?name:"(unknown)");
  else error[0]=0;
  return env->NewStringUTF(error);
}

// This reports Android's loader capabilities only; it does not test the HarmonyOS dma-buf bridge.
static bool has_extension(const VkExtensionProperties* props, u32 count, const char* name){ for(u32 i=0;i<count;i++)if(!strcmp(props[i].extensionName,name))return true; return false; }
extern "C" JNIEXPORT jstring JNICALL Java_moe_n4tsu_ash_Gpu_probe(JNIEnv* env,jclass){
  char text[768]; VkApplicationInfo app={VK_STRUCTURE_TYPE_APPLICATION_INFO,nullptr,"Droidmony probe",1,"Droidmony",1,VK_API_VERSION_1_0}; VkInstanceCreateInfo ci={VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,nullptr,0,&app,0,nullptr,0,nullptr}; VkInstance instance=VK_NULL_HANDLE;
  VkResult r=vkCreateInstance(&ci,nullptr,&instance); if(r!=VK_SUCCESS){ snprintf(text,sizeof text,"vkCreateInstance=%d",r); return env->NewStringUTF(text); }
  u32 count=0; r=vkEnumeratePhysicalDevices(instance,&count,nullptr); if(r!=VK_SUCCESS||!count){ snprintf(text,sizeof text,"no Vulkan physical device (result=%d, count=%u)",r,count); vkDestroyInstance(instance,nullptr); return env->NewStringUTF(text); }
  VkPhysicalDevice devices[16]; u32 used=count<16?count:16; r=vkEnumeratePhysicalDevices(instance,&used,devices); if(r!=VK_SUCCESS||!used){ snprintf(text,sizeof text,"physical-device enumeration failed: %d",r); vkDestroyInstance(instance,nullptr); return env->NewStringUTF(text); }
  VkPhysicalDeviceProperties properties; vkGetPhysicalDeviceProperties(devices[0],&properties); u32 n=0; r=vkEnumerateDeviceExtensionProperties(devices[0],nullptr,&n,nullptr); VkExtensionProperties* extensions=nullptr;
  if(r==VK_SUCCESS&&n){ extensions=(VkExtensionProperties*)calloc(n,sizeof(VkExtensionProperties)); if(!extensions){ vkDestroyInstance(instance,nullptr); return env->NewStringUTF("out of memory listing Vulkan extensions"); } u32 cap=n; r=vkEnumerateDeviceExtensionProperties(devices[0],nullptr,&cap,extensions); }
  if(r!=VK_SUCCESS){ snprintf(text,sizeof text,"%s; extension enumeration failed: %d",properties.deviceName,r); free(extensions); vkDestroyInstance(instance,nullptr); return env->NewStringUTF(text); }
  bool ahb=has_extension(extensions,n,"VK_ANDROID_external_memory_android_hardware_buffer"); bool memory_fd=has_extension(extensions,n,"VK_KHR_external_memory_fd"); bool dma=has_extension(extensions,n,"VK_EXT_external_memory_dma_buf"); bool modifier=has_extension(extensions,n,"VK_EXT_image_drm_format_modifier"); bool sem=has_extension(extensions,n,"VK_KHR_external_semaphore_fd"); bool fence=has_extension(extensions,n,"VK_KHR_external_fence_fd"); bool push=has_extension(extensions,n,"VK_KHR_push_descriptor");
  snprintf(text,sizeof text,"%s; API %u.%u.%u; AHB=%d memory-fd=%d dma-buf=%d DRM-modifier=%d semaphore-fd=%d fence-fd=%d push-descriptor=%d",properties.deviceName,VK_VERSION_MAJOR(properties.apiVersion),VK_VERSION_MINOR(properties.apiVersion),VK_VERSION_PATCH(properties.apiVersion),ahb,memory_fd,dma,modifier,sem,fence,push);
  free(extensions); vkDestroyInstance(instance,nullptr); return env->NewStringUTF(text);
}
