#pragma once
#if __has_include(<drm/drm.h>)
#include <drm/drm.h>
#else
#include <libdrm/drm.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static constexpr const char venus_icd[]="/vendor/lib64/passthrough/vulkan.venus.so";
static bool virtio_render_node(){
  int fd=open("/dev/dri/renderD128",O_RDWR|O_CLOEXEC);
  if(fd<0)return false;
  char name[16]={}; struct drm_version version={}; version.name=name; version.name_len=sizeof name-1;
  int r; do r=ioctl(fd,DRM_IOCTL_VERSION,&version); while(r<0&&errno==EINTR);
  int why=errno; close(fd);
  if(r<0){ errno=why; return false; }
  if(strcmp(name,"virtio_gpu")){ errno=ENODEV; return false; }
  return true;
}
