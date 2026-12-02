/* MIT. Real capture module with every device syscall replaced by a fixture.
 * Build: cc -std=c99 -O2 -Wall -Wextra -Werror capture-format-tests.c -o test
 * No physical or virtual capture device is opened by this executable. */
#define _POSIX_C_SOURCE 200809L
#include <time.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>
#include "capture-v4l2.h"

static unsigned checks, opens, closes, format_gets, tries, sets, queues, maps, unmaps, ons, offs;
static int mode, truncated, bad_frame;
static uint32_t current_format;
static unsigned char storage[3][25];
#define CHECK(v) do { checks++; if (!(v)) { fprintf(stderr,"CFFORMAT FAIL line=%d\n",__LINE__); exit(1); } } while (0)
static int fake_open(const char *p, int flags, ...) {
    CHECK(!strcmp(p,"/dev/video7"));
    CHECK((flags & (O_NONBLOCK|O_CLOEXEC|O_NOFOLLOW)) == (O_NONBLOCK|O_CLOEXEC|O_NOFOLLOW));
    opens++; return 42;
}
static int fake_close(int fd) { CHECK(fd==42); closes++; errno=EACCES; return 0; }
static int fake_fstat(int fd, struct stat *st) { CHECK(fd==42); memset(st,0,sizeof(*st));st->st_mode=S_IFCHR;return 0; }
static void *fake_mmap(void *p, size_t n, int prot, int flags, int fd, off_t off) {
    CHECK(!p && n==24 && fd==42 && prot==(PROT_READ|PROT_WRITE) && flags==MAP_SHARED);
    CHECK(off>=0 && off/4096<3); maps++; return storage[off/4096]+1;
}
static int fake_munmap(void *p, size_t n) {
    CHECK(n==24); CHECK(p==storage[0]+1 || p==storage[1]+1 || p==storage[2]+1);unmaps++;return 0;
}
static void fill_format(struct v4l2_format *f, uint32_t packing) {
    memset(&f->fmt,0,sizeof(f->fmt));
    f->fmt.pix.width=2;f->fmt.pix.height=2;f->fmt.pix.pixelformat=packing;
    f->fmt.pix.bytesperline=12;f->fmt.pix.sizeimage=24;f->fmt.pix.field=V4L2_FIELD_NONE;
    f->fmt.pix.colorspace=V4L2_COLORSPACE_SRGB;f->fmt.pix.quantization=V4L2_QUANTIZATION_FULL_RANGE;
}
static int fake_ioctl(int fd, unsigned long op, ...) {
    va_list ap;va_start(ap,op);void *p=va_arg(ap,void*);va_end(ap);CHECK(fd==42);
    if(op==VIDIOC_QUERYCAP) {
        struct v4l2_capability *c=p;memset(c,0,sizeof(*c));
        c->capabilities=V4L2_CAP_DEVICE_CAPS;c->device_caps=V4L2_CAP_VIDEO_CAPTURE|V4L2_CAP_STREAMING;return 0;
    }
    if(op==VIDIOC_G_FMT) {
        struct v4l2_format *f=p;CHECK(f->type==V4L2_BUF_TYPE_VIDEO_CAPTURE);format_gets++;
        if(mode==2 && format_gets==2) {errno=ENOLINK;return -1;}
        fill_format(f,(mode && format_gets==1) ? V4L2_PIX_FMT_MJPEG : current_format);
        if(mode==3 && format_gets==2) f->fmt.pix.colorspace=V4L2_COLORSPACE_BT2020;
        return 0;
    }
    if(op==VIDIOC_TRY_FMT) {
        struct v4l2_format *f=p;tries++;CHECK(f->fmt.pix.pixelformat==V4L2_PIX_FMT_YUYV);return 0;
    }
    if(op==VIDIOC_S_FMT) {
        struct v4l2_format *f=p;sets++;CHECK(f->fmt.pix.pixelformat==V4L2_PIX_FMT_YUYV);
        /* Deliberately different request/result: only following G_FMT is used. */
        f->fmt.pix.width=4;f->fmt.pix.height=1;return 0;
    }
    if(op==VIDIOC_REQBUFS) {struct v4l2_requestbuffers *r=p;CHECK(r->memory==V4L2_MEMORY_MMAP && r->count==3);return 0;}
    if(op==VIDIOC_QUERYBUF) {
        struct v4l2_buffer *b=p;CHECK(b->index<3);b->length=24;b->m.offset=b->index*4096;return 0;
    }
    if(op==VIDIOC_QBUF) {struct v4l2_buffer *b=p;CHECK(b->index<3);queues++;return 0;}
    if(op==VIDIOC_STREAMON) {CHECK(*(enum v4l2_buf_type*)p==V4L2_BUF_TYPE_VIDEO_CAPTURE);ons++;return 0;}
    if(op==VIDIOC_STREAMOFF) {offs++;return 0;}
    if(op==VIDIOC_DQBUF) {
        struct v4l2_buffer *b=p;b->index=0;b->bytesused=truncated ? 19 : 20;
        b->flags=bad_frame ? V4L2_BUF_FLAG_ERROR : 0;return 0;
    }
    CHECK(0);errno=ENOTTY;return -1;
}
#define open fake_open
#define close fake_close
#define fstat fake_fstat
#define mmap fake_mmap
#define munmap fake_munmap
#define ioctl fake_ioctl
#include "capture-v4l2.c"
#undef open
#undef close
#undef fstat
#undef mmap
#undef munmap
#undef ioctl

static void reset(int scenario) {
    opens=closes=format_gets=tries=sets=queues=maps=unmaps=ons=offs=0;
    mode=scenario;truncated=bad_frame=0;current_format=V4L2_PIX_FMT_XBGR32;errno=0;
    const unsigned char pixels[24]={0,0,255,255,255,0,0,0,99,99,99,99,0,255,0,128,255,255,255,17,88,88,88,88};
    for(unsigned n=0;n<3;n++) memcpy(storage[n]+1,pixels,sizeof(pixels));
}
static void pixel_tests(void) {
    struct fixture {uint32_t format;unsigned char red[4],blue[4];} cases[]={
        {V4L2_PIX_FMT_XBGR32,{0,0,255,199},{255,0,0,77}},
        {V4L2_PIX_FMT_ABGR32,{0,0,255,0},{255,0,0,255}},
        {V4L2_PIX_FMT_BGRX32,{199,0,0,255},{77,255,0,0}},
        {V4L2_PIX_FMT_BGRA32,{0,0,0,255},{255,255,0,0}},
        {V4L2_PIX_FMT_RGBX32,{255,0,0,199},{0,0,255,77}},
        {V4L2_PIX_FMT_RGBA32,{255,0,0,0},{0,0,255,255}},
        {V4L2_PIX_FMT_XRGB32,{199,255,0,0},{77,0,0,255}},
        {V4L2_PIX_FMT_ARGB32,{0,255,0,0},{255,0,0,255}}
    };
    for(unsigned n=0;n<sizeof(cases)/sizeof(cases[0]);n++) {
        unsigned char unaligned[25];memset(unaligned,201,sizeof(unaligned));
        memcpy(unaligned+1,cases[n].red,4);memcpy(unaligned+5,cases[n].blue,4);
        memcpy(unaligned+13,cases[n].blue,4);memcpy(unaligned+17,cases[n].red,4);
        CFCaptureLayout l={2,2,12,cases[n].format,0,0};uint32_t out[5]={0,0,0,0,0xdeadbeef};
        CHECK(cf_capture_convert(&l,unaligned+1,20,out,4)==0);
        CHECK(out[0]==0xff0000 && out[1]==0x0000ff && out[2]==0x0000ff && out[3]==0xff0000);
        CHECK(out[4]==0xdeadbeef);
        CHECK(cf_capture_convert(&l,unaligned+1,19,out,4)<0);
        CHECK(cf_capture_convert(&l,unaligned+1,20,out,3)<0);
        l.stride=7;CHECK(!cf_capture_layout_valid(&l,SIZE_MAX));
        CHECK(cf_capture_color_supported(l.format,V4L2_COLORSPACE_SRGB,0,V4L2_QUANTIZATION_FULL_RANGE,V4L2_XFER_FUNC_SRGB));
        CHECK(!cf_capture_color_supported(l.format,V4L2_COLORSPACE_SRGB,0,V4L2_QUANTIZATION_LIM_RANGE,V4L2_XFER_FUNC_SRGB));
        CHECK(!cf_capture_color_supported(l.format,V4L2_COLORSPACE_BT2020,0,0,V4L2_XFER_FUNC_DEFAULT));
        CHECK(!cf_capture_color_supported(l.format,V4L2_COLORSPACE_REC709,0,0,V4L2_XFER_FUNC_SMPTE2084));
    }
}
int main(void) {
    pixel_tests();
    for(int scenario=0;scenario<4;scenario++) {
        CFCapture c;uint32_t out[4];reset(scenario);cf_capture_init(&c);
        int rc=cf_capture_open(&c,"/dev/video7",false);
        if(scenario==2 || scenario==3) {
            CHECK(rc<0 && closes==1 && maps==0 && ons==0 && c.fd==-1);
            if(scenario==2) CHECK(errno==ENOLINK && !strcmp(c.error,"capture_get_format_failed"));
            else CHECK(errno==ENOTSUP && !strcmp(c.error,"capture_hdr_or_colorimetry_not_supported"));
            continue;
        }
        CHECK(rc==0 && c.layout.width==2 && c.layout.height==2 && c.layout.format==V4L2_PIX_FMT_XBGR32);
        CHECK(format_gets==(scenario ? 2U : 1U) && sets==(unsigned)scenario && tries==(unsigned)scenario);
        CHECK(maps==3 && queues==3 && ons==1);
        CHECK(cf_capture_next(&c,out,4)==1 && queues==4);
        CHECK(out[0]==0xff0000 && out[1]==0x0000ff && out[2]==0x00ff00 && out[3]==0xffffff);
        bad_frame=1;out[0]=0x123456;CHECK(cf_capture_next(&c,out,4)==0 && out[0]==0x123456);
        CHECK(cf_capture_close(&c)==0 && offs==1 && unmaps==3 && closes==1 && c.fd==-1);
    }
    CFCapture c;uint32_t out[4];reset(0);cf_capture_init(&c);CHECK(cf_capture_open(&c,"/dev/video7",false)==0);
    truncated=1;errno=0;CHECK(cf_capture_next(&c,out,4)<0 && !strcmp(c.error,"capture_frame_truncated"));
    CHECK(offs==1 && unmaps==3 && closes==1 && c.fd==-1);
    printf("CFFORMAT RESULT {\"passed\":true,\"checks\":%u,\"rgb32_formats\":8,\"normal_capture_module\":true,\"all_device_io_mocked\":true,\"physical_hdmi\":false}\n",checks);
    return 0;
}
