#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <fcntl.h>
#include "common.h"
#include "PcmStandby.h"
#include "sys/statvfs.h"
#include <sys/ioctl.h>
#include "sys/mman.h"
#include <dirent.h>
#include <limits.h>
#include <sys/reboot.h>
#include "lvgl.h"
#include "gui_guider.h"
#include "ui_async.h"
#include "linux/fb.h"
#include "unistd.h"
#include "bt_serial.h"
#include "tire_manager.h"
#include "storageDataApi.h"
#ifndef AWALIGN
#define AWALIGN(x, a)              ((a) * (((x) + (a) - 1) / (a)))
#endif

static int dispfd = -1;
static pthread_t g_screenshot_thread = 0;
static bool g_thread_should_exit = false;

/* 2026-12-09 启动崩溃兜底：现场日志连续 12 次启动都是
 *   open /dev/ion failed → SIGSEGV(fault_addr=0x8) → 看门狗重启
 * 崩溃点固定在 MPI_init 后的 AW_MPI_VDEC_SetVEFreq：ion 设备未就绪时
 * AW_MPI_SYS_Init 仍返回成功，但 cedarc 内部打不开 /dev/ion，VDEC 接口
 * 解引用空指针直接崩溃。这里在 MPP 初始化前阻塞等待 /dev/ion，
 * 并对 SYS_Init 做重试；等不到则返回 -1 由调用方降级，避免整机重启循环。 */
#define MPI_ION_WAIT_MS      30000   /* 阻塞等待 /dev/ion 的上限 */
#define MPI_ION_RETRY_MS     200     /* 轮询间隔 */
#define MPI_SYS_INIT_RETRY   5       /* SYS_Init 重试次数 */
#define MPI_G2D_OPEN_RETRY   5       /* g2d/ion_mem 打开重试次数 */

/* 阻塞等待 /dev/ion 可打开；0 就绪，-1 超时 */
static int mpi_wait_ion(int timeout_ms)
{
    int waited = 0;
    int fd;

    while (1) {
        fd = open("/dev/ion", O_RDWR);
        if (fd >= 0) {
            close(fd);
            if (waited > 0)
                printf("[MPI] /dev/ion ready after %dms\n", waited);
            return 0;
        }

        if (waited == 0) {
            printf("[MPI] /dev/ion not ready (errno=%d), block wait up to %dms\n",
                   errno, timeout_ms);
        } else if ((waited % 5000) == 0) {
            printf("[MPI] waiting /dev/ion ... %dms\n", waited);
        }

        if (waited >= timeout_ms)
            break;

        usleep(MPI_ION_RETRY_MS * 1000);
        waited += MPI_ION_RETRY_MS;
    }

    printf("[MPI] /dev/ion unavailable after %dms\n", timeout_ms);
    return -1;
}

int MPI_init(void){
    printf("#######--------------%s---%d---------------------\n",__func__,__LINE__);

    /* 1) 等 ion 设备就绪，再初始化 MPP（否则 cedarc 内部 open 失败后崩溃） */
    if (mpi_wait_ion(MPI_ION_WAIT_MS) != 0)
        return -1;

    MPP_SYS_CONF sysconf;
    memset(&sysconf, 0 , sizeof(MPP_SYS_CONF));
    sysconf.nAlignWidth = 32;
    AW_MPI_SYS_SetConf(&sysconf);

    /* 2) SYS_Init 失败重试：驱动刚就绪时偶发失败，不要直接放弃 */
    int ret = -1;
    int i;
    for (i = 0; i < MPI_SYS_INIT_RETRY; i++) {
        ret = AW_MPI_SYS_Init();
        if (ret >= 0)
            break;
        printf("[MPI] AW_MPI_SYS_Init failed ret=0x%x, retry %d/%d\n",
               ret, i + 1, MPI_SYS_INIT_RETRY);
        usleep(500 * 1000);
        if (mpi_wait_ion(3000) != 0)
            return -1;
    }
    if (ret < 0) {
        printf("sys MPI Init failed!");
        return -1;
    }

    /* 3) ion_mem 打开重试（g2d 与 cedarc 共用 ion） */
    int g2d_ret = -1;
    for (i = 0; i < MPI_G2D_OPEN_RETRY; i++) {
        g2d_ret = g2d_MemOpen();//ion_mem开启
        if (g2d_ret == 0)
            break;
        printf("[MPI] g2d_MemOpen failed ret=%d, retry %d/%d\n",
               g2d_ret, i + 1, MPI_G2D_OPEN_RETRY);
        usleep(200 * 1000);
    }
    if (g2d_ret != 0) {
        printf("[MPI] g2d_MemOpen failed, MPP unavailable\n");
        return -1;
    }
    return 0;
}

int g2dAllocMem(G2D_CTX *p_g2d_ctx){
    int size = AWALIGN(p_g2d_ctx->src_frm_info.frm_width, 16)*AWALIGN(p_g2d_ctx->src_frm_info.frm_height, 16);
    printf("src_frm_info format%d, dst_frm_info.format %d", p_g2d_ctx->src_frm_info.format, p_g2d_ctx->dst_frm_info.format);
    switch (p_g2d_ctx->src_frm_info.format)
    {
    case MM_PIXEL_FORMAT_YUV_SEMIPLANAR_420:
        p_g2d_ctx->src_frm_info.p_vir_addr[0] = (void *)g2d_allocMem(size);
        if(NULL == p_g2d_ctx->src_frm_info.p_vir_addr[0])
        {
            printf("malloc_src_frm_y_mem_failed\n");
            return -1;
        }

        p_g2d_ctx->src_frm_info.p_vir_addr[1] = (void *)g2d_allocMem(size/2);
        if(NULL == p_g2d_ctx->src_frm_info.p_vir_addr[1])
        {
            g2d_freeMem(p_g2d_ctx->src_frm_info.p_vir_addr[0]);
            printf("malloc_src_frm_c_mem_failed\n");    
            return -1;
        }

        p_g2d_ctx->src_frm_info.p_phy_addr[0] = (void *)g2d_getPhyAddrByVirAddr(p_g2d_ctx->src_frm_info.p_vir_addr[0]); 
        p_g2d_ctx->src_frm_info.p_phy_addr[1] = (void *)g2d_getPhyAddrByVirAddr(p_g2d_ctx->src_frm_info.p_vir_addr[1]);        
        break;
    
    case MM_PIXEL_FORMAT_RGB_888:
         p_g2d_ctx->src_frm_info.p_vir_addr[0] = (void *)g2d_allocMem(size*3);
        if(NULL == p_g2d_ctx->src_frm_info.p_vir_addr[0])
        {
            printf("malloc_src_frm_y_mem_failed\n");
            return -1;
        }
        p_g2d_ctx->src_frm_info.p_phy_addr[0] = (void *)g2d_getPhyAddrByVirAddr(p_g2d_ctx->src_frm_info.p_vir_addr[0]); 
        break;
    case MM_PIXEL_FORMAT_RGB_8888:
         p_g2d_ctx->src_frm_info.p_vir_addr[0] = (void *)g2d_allocMem(size*4);
        if(NULL == p_g2d_ctx->src_frm_info.p_vir_addr[0])
        {
            printf("malloc_src_frm_y_mem_failed\n");
            return -1;
        }
        p_g2d_ctx->src_frm_info.p_phy_addr[0] = (void *)g2d_getPhyAddrByVirAddr(p_g2d_ctx->src_frm_info.p_vir_addr[0]); 
        break;
    default :
        break;
    }

    int dsize = AWALIGN(p_g2d_ctx->dst_frm_info.frm_width, 16)*AWALIGN(p_g2d_ctx->dst_frm_info.frm_height, 16);
    switch (p_g2d_ctx->dst_frm_info.format)
    {
    case MM_PIXEL_FORMAT_YUV_SEMIPLANAR_420:
        p_g2d_ctx->dst_frm_info.p_vir_addr[0] = (void *)g2d_allocMem(dsize);
        if(NULL == p_g2d_ctx->dst_frm_info.p_vir_addr[0])
        {
            printf("malloc_dst_frm_info_mem0_failed\n");
            return -1;
        }else{
            printf("malloc_dst_frm_info_mem0_success\n");
        }

        p_g2d_ctx->dst_frm_info.p_vir_addr[1] = (void *)g2d_allocMem(dsize/2);
        if(NULL == p_g2d_ctx->dst_frm_info.p_vir_addr[1])
        {
            g2d_freeMem(p_g2d_ctx->dst_frm_info.p_vir_addr[0]);
            printf("malloc_dst_frm_info_c_mem1_failed\n");    
            return -1;
        }else{
            printf("malloc_dst_frm_info_mem1_success %d\n",p_g2d_ctx->dst_frm_info.format);
        }

        p_g2d_ctx->dst_frm_info.p_phy_addr[0] = (void *)g2d_getPhyAddrByVirAddr(p_g2d_ctx->dst_frm_info.p_vir_addr[0]); 
        p_g2d_ctx->dst_frm_info.p_phy_addr[1] = (void *)g2d_getPhyAddrByVirAddr(p_g2d_ctx->dst_frm_info.p_vir_addr[1]);        
        break;
    
    case MM_PIXEL_FORMAT_RGB_888:
         p_g2d_ctx->dst_frm_info.p_vir_addr[0] = (void *)g2d_allocMem(dsize*3);
        if(NULL == p_g2d_ctx->dst_frm_info.p_vir_addr[0])
        {
            printf("malloc_dst_frm_info_mem_failed\n");
            return -1;
        }else{
            printf("malloc_dst_frm_info_mem0_success %d\n", p_g2d_ctx->dst_frm_info.format);
        }
        p_g2d_ctx->dst_frm_info.p_phy_addr[0] = (void *)g2d_getPhyAddrByVirAddr(p_g2d_ctx->dst_frm_info.p_vir_addr[0]); 
        break;
    case MM_PIXEL_FORMAT_RGB_8888:
         p_g2d_ctx->dst_frm_info.p_vir_addr[0] = (void *)g2d_allocMem(dsize*4);
        if(NULL == p_g2d_ctx->dst_frm_info.p_vir_addr[0])
        {
            printf("malloc_dst_frm_info_mem_failed\n");
            return -1;
        }else{
            printf("malloc_dst_frm_info_mem0_success %d\n", p_g2d_ctx->dst_frm_info.format);
        }
        p_g2d_ctx->dst_frm_info.p_phy_addr[0] = (void *)g2d_getPhyAddrByVirAddr(p_g2d_ctx->dst_frm_info.p_vir_addr[0]); 
        break;
    default :
        break;
    }
    printf("malloc_g2d_mem_success\n");
    return 0;
}

void g2dFreeMem(G2D_CTX *p_g2d_ctx){
    printf("#######--------------%s---%d---------------------\n",__func__,__LINE__);
    if(NULL != p_g2d_ctx->src_frm_info.p_vir_addr[0]){
        g2d_freeMem(p_g2d_ctx->src_frm_info.p_vir_addr[0]);
    }
    if(NULL != p_g2d_ctx->src_frm_info.p_vir_addr[1]){
        g2d_freeMem(p_g2d_ctx->src_frm_info.p_vir_addr[1]);
    }
    // if(NULL != p_g2d_ctx->src_frm_info.p_vir_addr[2]){
    //     g2d_freeMem(p_g2d_ctx->src_frm_info.p_vir_addr[2]);
    // }
    if(NULL != p_g2d_ctx->dst_frm_info.p_vir_addr[0]){
        g2d_freeMem(p_g2d_ctx->dst_frm_info.p_vir_addr[0]);
    }
    // if(NULL != p_g2d_ctx->dst_frm_info.p_vir_addr[1]){
    //     g2d_freeMem(p_g2d_ctx->dst_frm_info.p_vir_addr[1]);
    // }
    // if(NULL != p_g2d_ctx->dst_frm_info.p_vir_addr[2]){
    //     g2d_freeMem(p_g2d_ctx->dst_frm_info.p_vir_addr[2]);
    // }
}

int G2dConvert_scale(G2D_CTX *p_g2d_ctx, int g2dfd)
{
    printf("#######--------------%s---%d---------------------\n",__func__,__LINE__);

    int ret = 0;
    g2d_blt_h blit;
    //config blit
    memset(&blit, 0, sizeof(g2d_blt_h));
    g2d_fmt_enh eSrcFormat, eDstFormat; 
    convert_PIXEL_FORMAT_E_to_g2d_fmt_enh(p_g2d_ctx->src_frm_info.format, &eSrcFormat);
    convert_PIXEL_FORMAT_E_to_g2d_fmt_enh(p_g2d_ctx->dst_frm_info.format, &eDstFormat);
    blit.flag_h = G2D_BLT_NONE_H;       // angle rotation used
    blit.src_image_h.format = eSrcFormat;
    blit.src_image_h.laddr[0] = (unsigned int)p_g2d_ctx->src_frm_info.p_phy_addr[0];
    blit.src_image_h.laddr[1] = (unsigned int)p_g2d_ctx->src_frm_info.p_phy_addr[1];
    blit.src_image_h.laddr[2] = (unsigned int)p_g2d_ctx->src_frm_info.p_phy_addr[2];
    //blit.src_image_h.haddr[] = 
    blit.src_image_h.width = p_g2d_ctx->src_frm_info.frm_width;
    blit.src_image_h.height = p_g2d_ctx->src_frm_info.frm_height;
    blit.src_image_h.align[0] = 0;
    blit.src_image_h.align[1] = 0;
    blit.src_image_h.align[2] = 0;
    blit.src_image_h.clip_rect.x = p_g2d_ctx->mSrcRect.RectX;
    blit.src_image_h.clip_rect.y = p_g2d_ctx->mSrcRect.RectY;
    blit.src_image_h.clip_rect.w = p_g2d_ctx->mSrcRect.RectW;
    blit.src_image_h.clip_rect.h = p_g2d_ctx->mSrcRect.RectH;
    blit.src_image_h.gamut = G2D_BT709;
    blit.src_image_h.bpremul = 0;
    //blit.src_image_h.alpha = 0xff;
    blit.src_image_h.mode = G2D_PIXEL_ALPHA;   //G2D_PIXEL_ALPHA, G2D_GLOBAL_ALPHA
    blit.src_image_h.fd = -1;
    blit.src_image_h.use_phy_addr = 1;

    //blit.dst_image_h.bbuff = 1;
    //blit.dst_image_h.color = 0xff;
    blit.dst_image_h.format = eDstFormat;
    blit.dst_image_h.laddr[0] = (unsigned int)p_g2d_ctx->dst_frm_info.p_phy_addr[0];
    blit.dst_image_h.laddr[1] = (unsigned int)p_g2d_ctx->dst_frm_info.p_phy_addr[1];
    blit.dst_image_h.laddr[2] = (unsigned int)p_g2d_ctx->dst_frm_info.p_phy_addr[2];
    //blit.dst_image_h.haddr[] = 
    blit.dst_image_h.width = p_g2d_ctx->dst_frm_info.frm_width;
    blit.dst_image_h.height = p_g2d_ctx->dst_frm_info.frm_height;
    blit.dst_image_h.align[0] = 0;
    blit.dst_image_h.align[1] = 0;
    blit.dst_image_h.align[2] = 0;
    blit.dst_image_h.clip_rect.x = p_g2d_ctx->mDstRect.RectX;
    blit.dst_image_h.clip_rect.y = p_g2d_ctx->mDstRect.RectY;
    blit.dst_image_h.clip_rect.w = p_g2d_ctx->mDstRect.RectW;
    blit.dst_image_h.clip_rect.h = p_g2d_ctx->mDstRect.RectH;
    blit.dst_image_h.gamut = G2D_BT709;
    blit.dst_image_h.bpremul = 0;
    //blit.dst_image_h.alpha = 0xff;
    blit.dst_image_h.mode = G2D_PIXEL_ALPHA;   //G2D_PIXEL_ALPHA, G2D_GLOBAL_ALPHA
    blit.dst_image_h.fd = -1;
    blit.dst_image_h.use_phy_addr = 1;

    ret = ioctl(g2dfd, G2D_CMD_BITBLT_H, (unsigned long)&blit);
    if(ret < 0)
    {
        printf("fatal error! bit-block(image) transfer failed[%d]", ret);
        system("cd /sys/class/sunxi_dump;echo 0x14A8000,0x14A8100 > dump;cat dump");
    }
    return ret;
}

int G2dConvert_rotate(G2D_CTX *p_g2d_ctx, int g2dfd, g2d_blt_flags_h ops)
{
    printf("#######--------------%s---%d---------------------\n",__func__,__LINE__);

    int ret = 0;
    g2d_blt_h blit;
    memset(&blit, 0, sizeof(g2d_blt_h));
    g2d_fmt_enh eSrcFormat, eDstFormat; 
    convert_PIXEL_FORMAT_E_to_g2d_fmt_enh(p_g2d_ctx->src_frm_info.format, &eSrcFormat);
    convert_PIXEL_FORMAT_E_to_g2d_fmt_enh(p_g2d_ctx->dst_frm_info.format, &eDstFormat);
   
    blit.flag_h = ops;
    blit.src_image_h.format = eSrcFormat;
    blit.src_image_h.laddr[0] = (unsigned int)p_g2d_ctx->src_frm_info.p_phy_addr[0];
    blit.src_image_h.laddr[1] = (unsigned int)p_g2d_ctx->src_frm_info.p_phy_addr[1];
    blit.src_image_h.laddr[2] = (unsigned int)p_g2d_ctx->src_frm_info.p_phy_addr[2];
    //blit.src_image_h.haddr[] = 
    blit.src_image_h.width = p_g2d_ctx->src_frm_info.frm_width;
    blit.src_image_h.height = p_g2d_ctx->src_frm_info.frm_height;
    blit.src_image_h.align[0] = 0;
    blit.src_image_h.align[1] = 0;
    blit.src_image_h.align[2] = 0;
    blit.src_image_h.clip_rect.x = p_g2d_ctx->mSrcRect.RectX;
    blit.src_image_h.clip_rect.y = p_g2d_ctx->mSrcRect.RectY;
    blit.src_image_h.clip_rect.w = p_g2d_ctx->mSrcRect.RectW;
    blit.src_image_h.clip_rect.h = p_g2d_ctx->mSrcRect.RectH;
    blit.src_image_h.gamut = G2D_BT709;
    blit.src_image_h.bpremul = 0;
    blit.src_image_h.mode = G2D_PIXEL_ALPHA;   //G2D_PIXEL_ALPHA, G2D_GLOBAL_ALPHA
    blit.src_image_h.fd = -1;
    blit.src_image_h.use_phy_addr = 1;

    blit.dst_image_h.format = eDstFormat;
    blit.dst_image_h.laddr[0] = (unsigned int)p_g2d_ctx->dst_frm_info.p_phy_addr[0];
    blit.dst_image_h.laddr[1] = (unsigned int)p_g2d_ctx->dst_frm_info.p_phy_addr[1];
    blit.dst_image_h.laddr[2] = (unsigned int)p_g2d_ctx->dst_frm_info.p_phy_addr[2];
    //blit.dst_image_h.haddr[] = 
    blit.dst_image_h.width = p_g2d_ctx->dst_frm_info.frm_width;
    blit.dst_image_h.height = p_g2d_ctx->dst_frm_info.frm_height;
    blit.dst_image_h.align[0] = 0;
    blit.dst_image_h.align[1] = 0;
    blit.dst_image_h.align[2] = 0;
    blit.dst_image_h.clip_rect.x = p_g2d_ctx->mDstRect.RectX;
    blit.dst_image_h.clip_rect.y = p_g2d_ctx->mDstRect.RectY;
    blit.dst_image_h.clip_rect.w = p_g2d_ctx->mDstRect.RectW;
    blit.dst_image_h.clip_rect.h = p_g2d_ctx->mDstRect.RectH;
    blit.dst_image_h.gamut = G2D_BT709;
    blit.dst_image_h.bpremul = 0;
    //blit.dst_image_h.alpha = 0xff;
    blit.dst_image_h.mode = G2D_PIXEL_ALPHA;   //G2D_PIXEL_ALPHA, G2D_GLOBAL_ALPHA
    blit.dst_image_h.fd = -1;
    blit.dst_image_h.use_phy_addr = 1;

    ret = ioctl(g2dfd, G2D_CMD_BITBLT_H, (unsigned long)&blit);
    if(ret < 0)
    {
        printf("fatal error! bit-block(image) transfer failed[%d]", ret);
        system("cd /sys/class/sunxi_dump;echo 0x14A8000,0x14A8100 > dump;cat dump");
    }

    return ret;
} 

int G2dConvert_formatconversion(G2D_CTX *p_g2d_ctx, int g2dfd)
{
    printf("#######--------------%s---%d---------------------\n",__func__,__LINE__);

    int ret = 0;
    g2d_blt_h blit;
    g2d_fmt_enh eSrcFormat, eDstFormat; 
    convert_PIXEL_FORMAT_E_to_g2d_fmt_enh(p_g2d_ctx->src_frm_info.format, &eSrcFormat);
    if(ret!=SUCCESS)
    {
        printf("fatal error! src pixel format[0x%x] is invalid!\n", p_g2d_ctx->src_frm_info.format);
        return -1;
    }
    convert_PIXEL_FORMAT_E_to_g2d_fmt_enh(p_g2d_ctx->dst_frm_info.format, &eDstFormat);
    if(ret!=SUCCESS)
    {
        printf("fatal error! src pixel format[0x%x] is invalid!\n", p_g2d_ctx->dst_frm_info.format);
        return -1;
    }
    printf("------%d-----------%d\n", eSrcFormat, eDstFormat);
    memset(&blit, 0, sizeof(g2d_blt_h));

    blit.flag_h = G2D_BLT_NONE_H;       // angle rotation used
    blit.src_image_h.format = eSrcFormat;
    blit.src_image_h.laddr[0] = (unsigned int)p_g2d_ctx->src_frm_info.p_phy_addr[0];
    blit.src_image_h.laddr[1] = (unsigned int)p_g2d_ctx->src_frm_info.p_phy_addr[1];
    blit.src_image_h.laddr[2] = (unsigned int)p_g2d_ctx->src_frm_info.p_phy_addr[2];
    //blit.src_image_h.haddr[] =
    blit.src_image_h.width = p_g2d_ctx->src_frm_info.frm_width;
    blit.src_image_h.height = p_g2d_ctx->src_frm_info.frm_height;
    blit.src_image_h.align[0] = 0;
    blit.src_image_h.align[1] = 0;
    blit.src_image_h.align[2] = 0;
    blit.src_image_h.clip_rect.x = p_g2d_ctx->mSrcRect.RectX;
    blit.src_image_h.clip_rect.y = p_g2d_ctx->mSrcRect.RectY;
    blit.src_image_h.clip_rect.w = p_g2d_ctx->mSrcRect.RectW;
    blit.src_image_h.clip_rect.h = p_g2d_ctx->mSrcRect.RectH;
    blit.src_image_h.gamut = G2D_BT709;
    blit.src_image_h.bpremul = 0;
    //blit.src_image_h.alpha = 0xff;
    blit.src_image_h.mode = G2D_PIXEL_ALPHA;   //G2D_PIXEL_ALPHA, G2D_GLOBAL_ALPHA
    blit.src_image_h.fd = -1;
    blit.src_image_h.use_phy_addr = 1;

    blit.dst_image_h.format = eDstFormat;
    blit.dst_image_h.laddr[0] = (unsigned int)p_g2d_ctx->dst_frm_info.p_phy_addr[0];
    blit.dst_image_h.laddr[1] = (unsigned int)p_g2d_ctx->dst_frm_info.p_phy_addr[1];
    blit.dst_image_h.laddr[2] = (unsigned int)p_g2d_ctx->dst_frm_info.p_phy_addr[2];
    //blit.dst_image_h.haddr[] =
    blit.dst_image_h.width = p_g2d_ctx->dst_frm_info.frm_width;
    blit.dst_image_h.height = p_g2d_ctx->dst_frm_info.frm_height;
    blit.dst_image_h.align[0] = 0;
    blit.dst_image_h.align[1] = 0;
    blit.dst_image_h.align[2] = 0;
    blit.dst_image_h.clip_rect.x = p_g2d_ctx->mDstRect.RectX;
    blit.dst_image_h.clip_rect.y = p_g2d_ctx->mDstRect.RectY;
    blit.dst_image_h.clip_rect.w = p_g2d_ctx->mDstRect.RectW;
    blit.dst_image_h.clip_rect.h = p_g2d_ctx->mDstRect.RectH;
    blit.dst_image_h.gamut = G2D_BT709;
    blit.dst_image_h.bpremul = 0;
    //blit.dst_image_h.alpha = 0xff;
    blit.dst_image_h.mode = G2D_PIXEL_ALPHA;   //G2D_PIXEL_ALPHA, G2D_GLOBAL_ALPHA
    blit.dst_image_h.fd = -1;
    blit.dst_image_h.use_phy_addr = 1;

    ret = ioctl(g2dfd, G2D_CMD_BITBLT_H, (unsigned long)&blit);
    if(ret < 0)
    {
        printf("fatal error! bit-block(image) transfer failed[%d]", ret);
        system("cd /sys/class/sunxi_dump;echo 0x14A8000,0x14A8100 > dump;cat dump");
    }

    return ret;
}

float PressureUnitConversion(float pressureData){
    printf("#######--------------%s---%d---------------------\n",__func__,__LINE__);

    float result = 0;
    if(!g_sys_Data.pressureUnit){//bar
        result = pressureData/14.5;       
    }else{
        result = pressureData*14.5;
    }
    return result;
}

float TempUnitConversion(int tempData){
    printf("#######--------------%s---%d---------------------\n",__func__,__LINE__);

    float result = 0;
    if(!g_sys_Data.tempUnit){//°C
        result = (tempData * 9/5) + 32;
    }else{
        result = (tempData - 32) * 5/9;
    }
    return result;
}

void SetBackLight(int brightness){
    if (accBacklightOff()) return;
    int value = 255 - (brightness * 255 + 50) / 100;
    if(dispfd < 0){
        dispfd = open(DISP_DEVICE, O_RDWR);
        if (dispfd < 0) {
            printf("open display dev fail!\n");
            return;
        }
    }
    unsigned long para[4] = {};
    para[0] = 0;
    para[1] = value;
    int ret = ioctl(dispfd, DISP_LCD_SET_BRIGHTNESS, (void *)para);
    printf("[backlight] pct=%d value=%d ret=%d errno=%d\n",
           brightness, value, ret, ret < 0 ? errno : 0);
}




void GetDiskSpace(uint64_t *totalsize, uint64_t *freeDisk)
{
    struct statvfs vfs;

    *totalsize = 0;
    *freeDisk  = 0;

    if (statvfs(TF_MOUNT_PIONT, &vfs) != 0) {
        perror("statvfs failed");
        return;
    }

    uint64_t block_size = vfs.f_frsize;

    *totalsize = (uint64_t)vfs.f_blocks * block_size;
    *freeDisk  = (uint64_t)vfs.f_bavail * block_size;

    uint64_t used = *totalsize - *freeDisk;

    printf("Total:   %" PRIu64 " MB (%.2f GB)\n",
           *totalsize / (1024 * 1024),
           (double)*totalsize / (1024 * 1024 * 1024));

    printf("Used:    %" PRIu64 " MB\n", used / (1024 * 1024));
    printf("Free:    %" PRIu64 " MB\n", *freeDisk / (1024 * 1024));
}

// 检测挂载点是否已挂载
static int check_mount_point_mounted(const char *mount_path) {
    FILE *fp = fopen("/proc/mounts", "r");
    if (!fp) {
        perror("无法打开 /proc/mounts");
        return 0;
    }
    
    char line[512];
    int found = 0;
    
    while (fgets(line, sizeof(line), fp)) {
        char device[256], path[256], type[256];
        
        if (sscanf(line, "%255s %255s %255s", device, path, type) == 3) {
            if (strcmp(path, mount_path) == 0) {
                // printf("√ 挂载点 '%s' 已挂载\n", mount_path);
                // printf("  设备: %s, 文件系统: %s\n", device, type);
                found = 1;
                break;
            }
        }
    }
    
    fclose(fp);
    
    return found;
}

bool checkTFCardMountProc(void){
//    printf("%s:%d\n",__func__,__LINE__);
    if(access("/dev/mmcblk0", F_OK) != 0){
        return false;
    }
    int ret = check_mount_point_mounted("/mnt/extsd");
    if(!ret){
        return false;
    }
    return true;    
}

int day_of_week_kim_larson(int year, int month, int day) {
    // 注意：1月和2月要当作上一年的13月和14月
    if (month < 3) {
        month += 12;
        year -= 1;
    }
    
    // 基姆拉尔森公式
    int weekday = (day + 2*month + 3*(month+1)/5 + year + year/4 - year/100 + year/400) % 7;
    
    // 返回0-6，0表示星期一，1表示星期二，...，6表示星期日
    return weekday;
}

/* 2026-11-11 恢复出厂：删除“本机设置类”持久化文件（TF 卡录像/图片不动）。
 * 路径出处（源文件改动时需同步）：
 *   /opt/work/data/last_phone_mode                             zlink_client.c
 *   /opt/work/data/tire_alarm_para.txt                         lvgl_main.c
 * 胎压配对 4 个文件（2026-12-03 起在 /opt/work/data/tire_pair_{front,rear}.txt、
 * tire_pair_h6_{front,rear}.txt）由 tire_pair_clear_all() 统一清理，顺带清内存配对/使能位
 * （tire_manager.c）。
 * 不删：
 *   /opt/private/ 下的任何文件（该分区只放激活文件，软件不读不写不删；bsd.bin 授权由
 *       BSD_auth 工具维护，删了 BSD 功能失效）
 *   /dev/mtd9 bootlogo.jpg 开机 logo（独立设置项，MTD 无“删除即默认”语义）
 *   /mnt/extsd/*           TF 卡录像与图片 */
static void factory_remove_persist_file(const char *path)
{
    if (access(path, F_OK) != 0) {
        return;
    }
    if (unlink(path) != 0) {
        printf("[factory] remove %s failed: %s\n", path, strerror(errno));
    } else {
        printf("[factory] removed %s\n", path);
    }
}

void RestorefactorySettings(void){
    printf("%s:%d\n",__func__,__LINE__);

    /* 蓝牙配对表在 BT 模块（goc）内部，只能下发 AT#CV 清除（bt_serial.c:513-515） */
    clear_BT_pair_info();

    /* 胎压配对：删文件 + 清内存 */
    tire_pair_clear_all();

    /* 上次互联模式：删掉后开机 zlink_load_phone_mode() 回落默认 CarPlay（zlink_client.c:1037） */
    factory_remove_persist_file("/opt/work/data/last_phone_mode");

    /* 胎压告警阈值：删掉后开机 tire_alarm_config_load() 读不到 → 用默认阈值（lvgl_main.c:375-382） */
    factory_remove_persist_file("/opt/work/data/tire_alarm_para.txt");

    /* GUI 全部设置项（backlight/language/resetFactory/... storageDataApi.h:10） */
    factory_remove_persist_file("/opt/work/storage_data.txt");

    /* 关自动保存：删除后到 reboot 的 3 秒窗口里，任何一次 storageData_setXxx 都会把整份内存
     * 数据（含 resetFactory=false）重写回文件（storageData.c:697-699），导致下次开机跳过语言
     * 选择、设置全部复原。关掉后窗口内的写只进内存；重启后 LvglService 以 auto_save=true
     * 重新 init（lvgl_main.c:1655），不影响后续保存。
     * reboot 失败的分支会恢复 auto_save=true（screen_SET_events_init.c / viidure_handle_api.c）。 */
    var_storage_set_auto_save(storageData, false);

    sync(); // 同步磁盘数据
}

void systemMeminfo(MemoryInfo* mem_info){
    FILE* fp = fopen("/proc/meminfo", "r");
    if (fp == NULL) {
        printf("无法打开/proc/meminfo\n");
        return -1;
    }
    char line[256];
    memset(mem_info, 0, sizeof(MemoryInfo));
    while (fgets(line, sizeof(line), fp)) {
        if (sscanf(line, "MemTotal: %lu kB", &mem_info->total) == 1) {
            continue;
        } else if (sscanf(line, "MemFree: %lu kB", &mem_info->free) == 1) {
            continue;
        } else if (sscanf(line, "MemAvailable: %lu kB", &mem_info->available) == 1) {
            continue;
        } else if (sscanf(line, "Buffers: %lu kB", &mem_info->buffers) == 1) {
            continue;
        } else if (sscanf(line, "Cached: %lu kB", &mem_info->cached) == 1) {
            continue;
        }
    }
    fclose(fp);
    return 0;  
}

// 保存为BMP文件
int save_as_bmp(const char *filename, unsigned char *data, unsigned int width, unsigned int height, unsigned int format) {
    FILE *fp = NULL;
    BITMAPFILEHEADER bmfh;
    BITMAPINFOHEADER bmih;
    unsigned char *bgr_buffer = NULL;
    unsigned int row, col;
    unsigned int bytes_per_pixel = 0;
    unsigned int bytes_per_line = 0;
    
    switch (format) {
        case DISP_FORMAT_ARGB_8888:
            bytes_per_pixel = 4;
            break;
        case DISP_FORMAT_RGB_888:
        case DISP_FORMAT_BGR_888:
            bytes_per_pixel = 3;
            break;
        case DISP_FORMAT_RGB_565:
        case DISP_FORMAT_BGR_565:
            bytes_per_pixel = 2;
            break;
        default:
            fprintf(stderr, "不支持的像素格式: 0x%x\n", format);
            return -1;
    }
    

    bytes_per_line = width * 3;  
    if (bytes_per_line % 4 != 0) {
        bytes_per_line = (bytes_per_line + 3) & ~3;  
    }
    
    // 分配BGR缓冲区
    bgr_buffer = (unsigned char *)malloc(height * bytes_per_line);
    if (bgr_buffer == NULL) {
        fprintf(stderr, "错误：无法分配BGR缓冲区\n");
        return -1;
    }
    
    // 转换颜色格式
    if (format == DISP_FORMAT_ARGB_8888) {

        for (row = 0; row < height; row++) {
            for (col = 0; col < width; col++) {
                unsigned int src_idx = (row * width + col) * 4;
                unsigned int dst_idx = (height - 1 - row) * bytes_per_line + col * 3;
                
               
                bgr_buffer[dst_idx + 0] = data[src_idx + 0];  // B
                bgr_buffer[dst_idx + 1] = data[src_idx + 1];  // G
                bgr_buffer[dst_idx + 2] = data[src_idx + 2];  // R
            }
        }
    } else if (format == DISP_FORMAT_RGB_888) {

        for (row = 0; row < height; row++) {
            for (col = 0; col < width; col++) {
                unsigned int src_idx = (row * width + col) * 3;
                unsigned int dst_idx = (height - 1 - row) * bytes_per_line + col * 3;
                
                bgr_buffer[dst_idx + 0] = data[src_idx + 0];  // B
                bgr_buffer[dst_idx + 1] = data[src_idx + 1];  // G
                bgr_buffer[dst_idx + 2] = data[src_idx + 2];  // R
            }
        }
    } else {
        fprintf(stderr, "警告：格式转换未完全实现，直接复制数据\n");
        memcpy(bgr_buffer, data, width * height * bytes_per_pixel);
    }
 
    memset(&bmfh, 0, sizeof(bmfh));
    bmfh.type = 0x4D42;  // "BM"
    bmfh.size = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) + 
                bytes_per_line * height;
    bmfh.offset = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    

    memset(&bmih, 0, sizeof(bmih));
    bmih.size = sizeof(BITMAPINFOHEADER);
    bmih.width = width;
    bmih.height = height;
    bmih.planes = 1;
    bmih.bit_count = 24;  
    bmih.size_image = bytes_per_line * height;
    bmih.x_pels_per_meter = 3780;  
    bmih.y_pels_per_meter = 3780;  

    fp = fopen(filename, "wb");
    if (fp == NULL) {
        perror("错误：无法创建BMP文件");
        free(bgr_buffer);
        return -1;
    }
    
    fwrite(&bmfh, sizeof(bmfh), 1, fp);
    fwrite(&bmih, sizeof(bmih), 1, fp);
    fwrite(bgr_buffer, 1, bytes_per_line * height, fp);
    fsync(fp);
    fclose(fp);
    free(bgr_buffer);
    printf("save file : %s\n", filename);
    return 0;
}


static int screenShotFun(char *output_filename){
    printf("%s:%d\n",__func__,__LINE__);

    if(!checkTFCardMountProc()) return -1;

    int fbfd = -1;
    void *fb_address = NULL;
    struct fb_fix_screeninfo finfo;
    struct fb_var_screeninfo vinfo;
    long int screen_size = 0; 
    if(dispfd < 0){
        dispfd = open(DISP_DEVICE, O_RDWR);
        if (dispfd < 0) {
            printf("open display dev fail!\n");
            return -1;
        }
    }
    
    if(access(DISP_CAPTUER_PATH, F_OK) != 0){
        system("mkdir /mnt/extsd/screenShot"); 
    }
    fbfd = open(DISP_FB, O_RDWR);
    if (fbfd < 0) {
        printf("open display fb fail!\n");
        close(dispfd);
        return -1;
    }
    if (ioctl(fbfd, FBIOGET_FSCREENINFO, &finfo) == -1) {
        printf("Error reading fixed screen info\n");
        close(fbfd);
        return NULL;
    }
    if (ioctl(fbfd, FBIOGET_VSCREENINFO, &vinfo) == -1) {
        printf("Error reading variable screen info\n");
        close(fbfd);
        return NULL;
    }
    printf("smem_len=%u line_length=%u yres_virtual=%u\n",
       finfo.smem_len,
       finfo.line_length,
       vinfo.yres_virtual);

    // screen_size = vinfo.yres_virtual * finfo.line_length;
    // fb_address = (char *)mmap(0, screen_size, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
    screen_size = finfo.smem_len;
    fb_address = mmap(NULL, screen_size, PROT_READ, MAP_SHARED, fbfd, 0);
    if (fb_address == (char *)-1) {
        printf("Error mapping framebuffer device to memory\n");
        close(fbfd);
        return NULL;
    }
    unsigned long arg[3];
    disp_capture_info info;
    memset(&info, 0, sizeof(disp_capture_info));
    arg[0] = 0;
    if(ioctl(dispfd, DISP_CAPTURE_START, (void*)arg) != 0){
        printf("disp capture fail1\n");
        return -1;
    }

    int screen_width = ioctl(dispfd, DISP_GET_SCN_WIDTH, (void*)arg);
    int screen_height = ioctl(dispfd, DISP_GET_SCN_HEIGHT, (void*)arg);
    info.window.x = 0;
    info.window.y = 0;
    info.window.width = screen_width;
    info.window.height = screen_height;
    info.out_frame.format = DISP_FORMAT_ARGB_8888;
    info.out_frame.size[0].width = screen_width;
    info.out_frame.size[0].height = screen_height;
    info.out_frame.crop.x = 0;
    info.out_frame.crop.y = 0;
    info.out_frame.crop.width = screen_width;
    info.out_frame.crop.height = screen_height;
    info.out_frame.addr[0] = fb_address; //buffer address
    arg[0] = 0;//显示通道0
    arg[1] = (unsigned long)&info;
    if(ioctl(dispfd, DISP_CAPTURE_COMMIT, (void*)arg) != 0){
        printf("start disp capture fail1\n");
        return -1;
    }

    if(ioctl(dispfd, DISP_CAPTURE_STOP, (void*)arg) != 0){
        printf("stop disp capture fail1\n");
        return -1;
    }
    char str[50] = {};
    sprintf(str, "%s/%s", DISP_CAPTUER_PATH, output_filename);
    if (output_filename) {
        save_as_bmp(str, fb_address, screen_width, screen_height, DISP_FORMAT_ARGB_8888);
    }  
    if (fb_address) {
        munmap(fb_address, finfo.smem_len);
    }
    if (fbfd >= 0) {
        close(fbfd);
    }
    // if (dispfd >= 0) {
    //     close(dispfd);
    // } 
    sync();
    return 0;
}

static void* screenshot_thread_func(void* arg) {
    thread_map_log("screenshot_thread");
    printf("Screenshot thread started\n");
    int g_pic_num = 0;
    while (1) {
        g_thread_should_exit = !checkTFCardMountProc();
        uint64_t total, free;
        GetDiskSpace(&total, &free);
        if(free < ((uint64_t)50 * 1024 * 1024)){
            g_thread_should_exit =true;
        }

        if (g_thread_should_exit) {
            printf("Screenshot thread exiting by request\n");
            break;
        }
        

        char filename[32];
        snprintf(filename, sizeof(filename), "pic%d.bmp", g_pic_num);
        g_pic_num++;
        screenShotFun(filename);
        for (int i = 0; i < 20; i++) {
            if (g_thread_should_exit) {
                printf("Screenshot thread exiting during sleep\n");
                goto thread_exit;
            }
            usleep(100000);  // 100ms
        }
    }
    
thread_exit:
    printf("Screenshot thread stopped. Total pictures: %d\n", g_pic_num);
    return NULL;
}

// 启动截图线程
bool screenshot_thread_start(void) {
    g_thread_should_exit = false;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    
    int err = pthread_create(&g_screenshot_thread, &attr, screenshot_thread_func, NULL);
    pthread_attr_destroy(&attr);
    if (err != 0) {
        printf("Failed to create screenshot thread: %s\n", strerror(err));
        return false;
    }
    
    printf("Screenshot thread created successfully (ID: %lu)\n",  (unsigned long)g_screenshot_thread);

    return true;
}

// 停止截图线程
bool screenshot_thread_stop(void) {
    g_thread_should_exit = true;  
    return true;
}

int enableDispBackLight(void){
    printf("%s:%d\n",__func__,__LINE__);
    if(dispfd < 0){
        dispfd = open(DISP_DEVICE, O_RDWR);
        if (dispfd < 0) {
            printf("open display dev fail!\n");
            return -1;
        }
    }
    unsigned long arg[3];
    arg[0] = 0;//显示通道0
    if(ioctl(dispfd, DISP_LCD_BACKLIGHT_ENABLE, (void*)arg) != 0){
        printf("enableDispBackLight fail\n");
        return -1;
    }
    return 0;
}

int disableDispBackLight(void){
    printf("%s:%d\n",__func__,__LINE__);
    if(dispfd < 0){
        dispfd = open(DISP_DEVICE, O_RDWR);
        if (dispfd < 0) {
            printf("open display dev fail!\n");
            return -1;
        }
    }
    unsigned long arg[3];
    arg[0] = 0;//显示通道0
    if(ioctl(dispfd, DISP_LCD_BACKLIGHT_DISABLE, (void*)arg)){
        printf("disableDispBackLight fail");
        return -1;
    } 
    return 0;
}

float KmToMile(float km){
    return (km/1.609344f);
}

/* 判断闰年 */
static bool is_leap_year(int year)
{
    return ((year % 4 == 0 && year % 100 != 0) || (year % 400 == 0));
}

/* 每月天数 */
static int days_in_month(int year, int month)
{
    static const int days[12] = {
        31, 28, 31, 30, 31, 30,
        31, 31, 30, 31, 30, 31
    };

    if (month == 2 && is_leap_year(year))
        return 29;

    return days[month - 1];
}

/* 2026-11-20：时区支持半小时制，offset 单位由“小时”改为“分钟”（-720 ~ +720）。 */
void TTime_ApplyUtcOffset(const TTime *src, int offset_min, TTime *dst)
{
    /* 先把时/分折算成当天分钟数，处理跨天进位/借位，再拆回时/分 */
    int total = src->nHour * 60 + src->nMinute + offset_min;
    int8_t day_offset = (int8_t)(total / 1440);

    total %= 1440;
    if (total < 0)
    {
        total += 1440;
        day_offset--;
    }

    /* 拷贝基本数据 */
    *dst = *src;
    dst->nHour = (BYTE)(total / 60);
    dst->nMinute = (BYTE)(total % 60);

    /* 日期调整 */
    if (day_offset != 0)
    {
        int16_t day = dst->nDay + day_offset;

        if (day < 1)
        {
            dst->nMonth--;
            if (dst->nMonth < 1)
            {
                dst->nMonth = 12;
                dst->nYear--;
            }
            dst->nDay = days_in_month(dst->nYear, dst->nMonth);
        }
        else if (day > days_in_month(dst->nYear, dst->nMonth))
        {
            dst->nDay = 1;
            dst->nMonth++;
            if (dst->nMonth > 12)
            {
                dst->nMonth = 1;
                dst->nYear++;
            }
        }
        else
        {
            dst->nDay = (BYTE)day;
        }
    }

}
