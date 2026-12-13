#ifndef _FFCONF_DEFINED
#define _FFCONF_DEFINED

#include "sdkconfig.h"

/*---------------------------------------------------------------------------/
/  Configurations of FatFs Module (with exFAT support for ESP32-P4 Copyparty)
/---------------------------------------------------------------------------*/

#define FFCONF_DEF	80286	/* Revision ID */

#define FF_FS_READONLY	0
#define FF_FS_MINIMIZE	0
#define FF_USE_FIND		0
#define FF_USE_MKFS		1
#define FF_USE_FASTSEEK	CONFIG_FATFS_USE_FASTSEEK
#define FF_USE_EXPAND	1
#define FF_USE_CHMOD	1
#define FF_USE_LABEL	CONFIG_FATFS_USE_LABEL
#define FF_USE_FORWARD	0

#if defined(CONFIG_FATFS_USE_STRFUNC_WITHOUT_CRLF_CONV)
#define FF_USE_STRFUNC 1
#elif defined(CONFIG_FATFS_USE_STRFUNC_WITH_CRLF_CONV)
#define FF_USE_STRFUNC 2
#else
#define FF_USE_STRFUNC 0
#endif

#ifdef CONFIG_FATFS_PRINT_LLI
#define FF_PRINT_LLI	1
#else
#define FF_PRINT_LLI	0
#endif

#ifdef CONFIG_FATFS_PRINT_FLOAT
#define FF_PRINT_FLOAT	1
#else
#define FF_PRINT_FLOAT	0
#endif

#if defined(CONFIG_FATFS_STRF_ENCODE_ANSI)
#define FF_STRF_ENCODE	0
#elif defined(CONFIG_FATFS_STRF_ENCODE_UTF16LE)
#define FF_STRF_ENCODE	1
#elif defined(CONFIG_FATFS_STRF_ENCODE_UTF16BE)
#define FF_STRF_ENCODE	2
#else
#define FF_STRF_ENCODE	3
#endif

#define FF_CODE_PAGE	CONFIG_FATFS_CODEPAGE

#if defined(CONFIG_FATFS_LFN_STACK)
#define FF_USE_LFN    2
#elif defined(CONFIG_FATFS_LFN_HEAP)
#define FF_USE_LFN    3
#else
#define FF_USE_LFN    0
#endif

#ifdef CONFIG_FATFS_MAX_LFN
#define FF_MAX_LFN    CONFIG_FATFS_MAX_LFN
#endif

#ifdef CONFIG_FATFS_API_ENCODING_UTF_8
#define FF_LFN_UNICODE      2
#else
#define FF_LFN_UNICODE      0
#endif

#define FF_LFN_BUF		255
#define FF_SFN_BUF		12

#define FF_FS_RPATH		0

#define FF_VOLUMES		CONFIG_FATFS_VOLUME_COUNT

#define FF_STR_VOLUME_ID	0
#define FF_VOLUME_STRS		"RAM","NAND","CF","SD","SD2","USB","USB2","USB3"

#define FF_MULTI_PARTITION	1

#define FF_SS_SDCARD      512
#define FF_SS_WL          CONFIG_WL_SECTOR_SIZE

#define FF_MIN_SS     MIN(FF_SS_SDCARD, FF_SS_WL)
#define FF_MAX_SS     MAX(FF_SS_SDCARD, FF_SS_WL)

#ifdef CONFIG_FATFS_FS_EXFAT
#define FF_FS_EXFAT		1
#define FF_LBA64		1
#else
#define FF_FS_EXFAT		0
#define FF_LBA64		0
#endif

#define FF_MIN_GPT		0x10000000
#define FF_USE_TRIM		1

#define FF_FS_TINY		(!CONFIG_FATFS_PER_FILE_CACHE)

#define FF_FS_NORTC		0
#define FF_NORTC_MON	1
#define FF_NORTC_MDAY	1
#define FF_NORTC_YEAR	2026

#define FF_FS_NOFSINFO	(CONFIG_FATFS_DONT_TRUST_FREE_CLUSTER_CNT << 0 | CONFIG_FATFS_DONT_TRUST_LAST_ALLOC << 1)

#define FF_FS_LOCK		CONFIG_FATFS_FS_LOCK
#define FF_FS_REENTRANT	1
#define FF_FS_TIMEOUT	(CONFIG_FATFS_TIMEOUT_MS / portTICK_PERIOD_MS)

#define FF_USE_DYN_BUFFER CONFIG_FATFS_USE_DYN_BUFFERS

#include <sys/param.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

void* ff_memalloc (unsigned msize);
void ff_memfree(void*);

#define disk_initialize     ff_disk_initialize
#define disk_status         ff_disk_status
#define disk_read           ff_disk_read
#define disk_write          ff_disk_write
#define disk_ioctl          ff_disk_ioctl

#endif /* _FFCONF_DEFINED */
