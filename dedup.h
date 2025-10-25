#ifndef _DEMO_H_
#define _DEMO_H_

#include <linux/ioctl.h>
#include <stdbool.h> 

/*Macros to help debuging*/
#undef PDEBUG
#ifdef DEMO_DEBUG
    #ifdef __KERNEL__
        #define PDEBUG(fmt, args...) printk(KERN_DEBUG "DEMO:" fmt,## args)
    #else
        #define PDEBUG(fmt, args...) fprintf(stderr, fmt, ## args)
    #endif
#else
#define PDEBUG(fmt, args...)
#endif

#define BUFFER_SIZE 40960
#define PROCESS_NUM 16
#define DEMO_MAJOR 224
#define DEMO_MINOR 0
#define CMD_START_USERFAULT _IOW('L', 1, unsigned long)
#define CMD_CHECK_NVDRIVER _IOW('L', 2, unsigned long)
#define CMD_FREE_ADDR _IOW('L', 3, unsigned long)
#define CMD_UPDATE_PAGEFAULT _IOW('L', 4, unsigned long)

int pid_cur = 0;
int pids[PROCESS_NUM];
int dedup_cur[PROCESS_NUM];
unsigned long dedup_page[PROCESS_NUM][BUFFER_SIZE];
bool dedup_flag[PROCESS_NUM][BUFFER_SIZE];

int alloc_cur[PROCESS_NUM];
unsigned long alloc_page[PROCESS_NUM][BUFFER_SIZE];
bool alloc_flag[PROCESS_NUM][BUFFER_SIZE];

struct dedup_dev {
    struct cdev cdev;
};

struct fault_info {
    unsigned long fault_addr;
    pid_t pid;
    int fault_type;
};

typedef struct update_pagefault_args {
    unsigned long page_addr;  
    int fault_type;   
    int num_pages;   
} update_pagefault_args;

ssize_t dedup_read(struct file *filp, char __user *buf, size_t count, loff_t *f_pos);
ssize_t dedup_write(struct file *filp, const char __user *buf, size_t count, loff_t *f_pos);
long dedup_ioctl(struct file *filp, unsigned int cmd, unsigned long arg);

#endif
