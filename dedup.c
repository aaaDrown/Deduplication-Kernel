#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/fdtable.h>
#include <linux/errno.h>
#include <linux/types.h>
#include <linux/fcntl.h>
#include <linux/cdev.h>
#include <linux/version.h>
#include <linux/vmalloc.h>
#include <linux/ctype.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include "dedup.h"
#include "nvidia-uvm/uvm_forward_decl.h"
#include "nvidia-uvm/uvm_va_space.h"
#include "nvidia-uvm/uvm_hal.h"
#include "nvidia-uvm/uvm_user_channel.h"
#include "linux/wait.h"

MODULE_AUTHOR("Sunny");
MODULE_LICENSE("Dual BSD/GPL");

#define MATCH_NV_VERSION 570
#define DEDUP_PAGE_MASK (~((1UL << 21) - 1)) 

struct dedup_dev *demo_devices;
extern struct uvm_va_space_struct *g_shared_va_space;
unsigned int (*ori_parse_entry)(uvm_parent_gpu_t *parent_gpu, NvU32 index, uvm_fault_buffer_entry_t *buffer_entry) = NULL;

struct orion_gpu_info {
    uvm_fault_buffer_hal_t *fault_buffer_hal;
    int open_cnt;
} g_gpu_info;

DEFINE_SPINLOCK(fault_lock);

static LIST_HEAD(wait_list);

struct waitThread {
    struct list_head list;
    uvm_va_space_t *va_space;
    int devId;
    volatile unsigned long fault_addr;
    wait_queue_head_t wait_queue;
    wait_queue_head_t complete_queue;
    spinlock_t lock;

    unsigned long last_fault_addr;
    int fault_type;
    int pid_idx;
};

void update_pagefault(unsigned long fault_addr, int fault_type, int num_pages) {
    // 获取pid
    int pid = current->tgid;
    int pid_idx = -1;
    int i,j;
    for(i = 0; i < pid_cur; i++) {
        if(pids[i] == pid) {
            pid_idx = i;
            break;
        }
    }

    if (fault_type == 0) {
        for (j = 0; j < num_pages; j++) {
            unsigned long page_addr = fault_addr + j * PAGE_SIZE;
            for(i = 0; i < alloc_cur[pid_idx]; i++) {
                if(alloc_page[pid_idx][i] == page_addr) {
                    alloc_flag[pid_idx][i] = false;
                    return;
                }
            }
            if (alloc_cur[pid_idx] >= BUFFER_SIZE) {
                printk("ERROR: alloc_cur >= BUFFER_SIZE\n");
            }
            alloc_page[pid_idx][alloc_cur[pid_idx]++] = page_addr; 
        }
    } else if (fault_type == 3) {
        for(i = 0; i < dedup_cur[pid_idx]; i++) {
            if(dedup_page[pid_idx][i] == fault_addr) {
                dedup_flag[pid_idx][i] = false;
                return;
            }
        }
        if (dedup_cur[pid_idx] >= BUFFER_SIZE) {
            printk("ERROR: dedup_cur >= BUFFER_SIZE\n");
        }
        dedup_page[pid_idx][dedup_cur[pid_idx]++] = fault_addr;
    }
    //printk("update page fault: fault_addr=%lx, pid=%d\n", fault_addr, current->tgid); 
}

int dedup_open(struct inode *inode, struct file *filp)
{
    //TODO dedup_release解决槽位被用完的问题
    int i;
    int pid = current->tgid;
    pids[pid_cur] = pid;
    dedup_cur[pid_cur] = 0;
    // alloc_cur[pid_cur] = 0;
    for(i = 0; i < BUFFER_SIZE; i++) {
        dedup_page[pid_cur][i] = 0;
        dedup_flag[pid_cur][i] = false;
        // alloc_page[pid_cur][i] = 0;
        // alloc_flag[pid_cur][i] = false;
    } 
    struct waitThread *waitThread = (struct waitThread *)kmalloc(sizeof(struct waitThread), GFP_KERNEL);

    init_waitqueue_head(&waitThread->wait_queue);
    waitThread->fault_addr = 0;
    waitThread->last_fault_addr = 0;
    waitThread->pid_idx = pid_cur;
    pid_cur++;
    spin_lock_init(&waitThread->lock);
    INIT_LIST_HEAD(&waitThread->list);
    waitThread->devId = -1;
    filp->private_data = waitThread;
    printk("demo_open successfully, filp=%lx private=%lx, pid=%d\n", (unsigned long)filp, (unsigned long)filp->private_data, current->tgid);
    return 0;
}

int dedup_release(struct inode *inode, struct file *filp)
{
    int dev_id = -1;

    if (filp && filp->private_data) {
        struct waitThread *wtThread = (struct waitThread *)filp->private_data;
        wtThread->fault_addr = 0;
        dev_id = wtThread->devId;
    }

    spin_lock(&fault_lock);
    if (dev_id >= 0) {
        g_gpu_info.open_cnt--;
        if (g_gpu_info.open_cnt == 0 && g_gpu_info.fault_buffer_hal) {
            g_gpu_info.fault_buffer_hal->parse_replayable_entry = ori_parse_entry;
            g_gpu_info.fault_buffer_hal = NULL;
        }
    }

    if (filp && filp->private_data) {
        struct waitThread *wtThread = (struct waitThread *)filp->private_data;
        list_del(&wtThread->list);
        kfree((void *)filp->private_data);
        filp->private_data = NULL;
    }
    spin_unlock(&fault_lock);
    printk("demo_release, filp=%lx, private=%lx, pid=%d\n", (unsigned long)filp, (unsigned long)filp->private_data, current->tgid);
    return 0;
}

ssize_t dedup_read(struct file *filp, char __user *buf, size_t count, loff_t *f_pos)
{
    struct fault_info info = {0};
    struct waitThread *wThread = (struct waitThread *)filp->private_data;
    
    wait_event_interruptible_timeout(wThread->wait_queue, 
                                    wThread->fault_addr, 
                                    msecs_to_jiffies(10000));
    
    if (wThread->fault_addr) {
        info.fault_addr = wThread->fault_addr;
        info.pid = current->tgid;
        info.fault_type = wThread->fault_type;
        
        if (count < sizeof(info)) return -EINVAL;
        printk("demo_read: info.fault_addr=%lx info.fault_type=%d base_addr=%lx info.pid=%d\n", info.fault_addr, info.fault_type, info.fault_addr & DEDUP_PAGE_MASK, info.pid, info.fault_type);
        
        if (copy_to_user(buf, &info, sizeof(info))) {
            return -EFAULT;
        }
        
        return sizeof(info); 
    }
    return 0; 
}

ssize_t dedup_write(struct file *filp, const char __user *buf, size_t count, loff_t *f_pos)
{
    ssize_t retval = -ENOMEM;
    struct waitThread *wThread = (struct waitThread *)filp->private_data;
    printk("demo_write: fault_addr=%lx base_addr=%lx pid=%d done\n", wThread->fault_addr, wThread->fault_addr & DEDUP_PAGE_MASK, current->tgid);
    wThread->fault_addr = 0;
    retval = 0;

    return retval;
}

unsigned int my_parse_entry(uvm_parent_gpu_t *parent_gpu, NvU32 index, uvm_fault_buffer_entry_t *buffer_entry) {
    struct waitThread *wtThread;
    int wake_done = 0;
    int pid = current->tgid;
    struct uvm_gpu_va_space_struct *gpu_va_space;
    unsigned long start_jiffies = 0;

    ori_parse_entry(parent_gpu, index, buffer_entry);

    spin_lock(&fault_lock);
    list_for_each_entry(wtThread, &wait_list, list) {
        struct uvm_user_channel_struct *user_channel;
        uvm_gpu_id_t gpu_id_temp;
        gpu_id_temp.val = parent_gpu->id.val;
        gpu_va_space = wtThread->va_space->gpu_va_spaces[uvm_id_gpu_index(gpu_id_temp)];
        if (gpu_va_space == NULL || uvm_gpu_va_space_state(gpu_va_space) != UVM_GPU_VA_SPACE_STATE_ACTIVE || atomic_read(&gpu_va_space->va_space->user_channels_stopped)) {
            continue;
        }

        // printk("G:handling buffer_entry->fault_address=%lx  base_addr=%lx\n", buffer_entry->fault_address, buffer_entry->fault_address & DEDUP_PAGE_MASK);

        list_for_each_entry_reverse(user_channel, &gpu_va_space->registered_channels, list_node) {
            // 通过计算流地址实现进程隔离
            if (user_channel->instance_ptr.addr.address == buffer_entry->instance_ptr.address) {
                unsigned long current_page = buffer_entry->fault_address & DEDUP_PAGE_MASK;
                //4KB上报去重
                int i;
                bool fault_found = false;
                if (buffer_entry->fault_type == 0) {
                    for(i = 0; i < alloc_cur[wtThread->pid_idx]; i++) {
                        if(alloc_page[wtThread->pid_idx][i] == current_page) {
                            fault_found = true;
                            if (alloc_flag[wtThread->pid_idx][i] == true) {
                                goto out;
                            } else {
                                alloc_flag[wtThread->pid_idx][i] = true;
                                break;
                            }
                        }
                    }
                } else if (buffer_entry->fault_type == 3) {
                    for(i = 0; i < dedup_cur[wtThread->pid_idx]; i++) {
                        if(dedup_page[wtThread->pid_idx][i] == current_page) {
                            fault_found = true;
                            if (dedup_flag[wtThread->pid_idx][i] == true) {
                                goto out;
                            } else {
                                dedup_flag[wtThread->pid_idx][i] = true;
                                break;
                            }
                        }
                    }
                } else {
                    goto out;
                }
                if (!fault_found)
                    goto out;
                
                //printk("GSH:handling buffer_entry->fault_address=%lx  base_addr=%lx\n", buffer_entry->fault_address, buffer_entry->fault_address & DEDUP_PAGE_MASK);
                start_jiffies = jiffies;
                while (wtThread->fault_addr != 0) {
                    if (jiffies_to_msecs(jiffies - start_jiffies) > 10000) {
                        printk("WARNING: dedup_dev handle fault timeout, addr: %lx\n", wtThread->fault_addr);
                        printk("G3:handling buffer_entry->fault_address=%lx  base_addr=%lx\n", buffer_entry->fault_address, buffer_entry->fault_address & DEDUP_PAGE_MASK);
                        goto out;
                    }
                    usleep_range(5, 20);
                }

                wtThread->fault_addr = buffer_entry->fault_address;
                wtThread->fault_type = buffer_entry->fault_type;

                wake_done = 1;
                
                spin_unlock(&fault_lock);
                wake_up_interruptible(&wtThread->wait_queue);
                goto wake_done;
            }
        }
    }
    if (!wake_done) {
        printk("WARNING: dedup_dev cannot find gpu, addr=0x%lx, pid=%d\n", wtThread->fault_addr, current->tgid);
        goto out;
    }

wake_done:
    start_jiffies = jiffies;
    while(1) {
        if (wtThread->fault_addr == 0) {
            break;
        }
        if (jiffies_to_msecs(jiffies - start_jiffies) > 10000) {
            printk("WARNING: dedup_dev handle fault timeout, addr=0x%lx, pid=\n", wtThread->fault_addr, current->tgid);
	        // dump_stack();
            break;
        }
        usleep_range(5, 20);
    }
    return 0;

out:
    spin_unlock(&fault_lock);
    return 0;
}

void print_uvm_va_space_info(struct uvm_va_space_struct *va_space)
{
    printk("va_space=%lx\n", g_shared_va_space);
    if (!va_space) {
        printk("UVM VA Space: NULL pointer\n");
        return;
    }

    printk("=== UVM VA Space Information ===\n");
    
    // 基本注册信息
    printk("Registered GPUs count: %d\n", 
           uvm_processor_mask_get_count(&va_space->registered_gpus));
    printk("Faultable processors count: %d\n",
           uvm_processor_mask_get_count(&va_space->faultable_processors));
    
    // GPU VA空间信息
    printk("GPU VA spaces registered: %d\n",
           uvm_processor_mask_get_count(&va_space->registered_gpu_va_spaces));
    
    // 锁定状态
    printk("User channels stopped: %d\n", 
           atomic_read(&va_space->user_channels_stopped));
    printk("New registrations disallowed: %d\n",
           va_space->disallow_new_registers);
    
    printk("Address space mapping: %px\n", va_space->mapping);
    
    // 原子操作支持
    printk("System-wide atomics enabled processors: %d\n",
           uvm_processor_mask_get_count(&va_space->system_wide_atomics_enabled_processors));
    
    // 初始化标志
    printk("Initialization flags: 0x%llx\n", va_space->initialization_flags);
    
    // 延迟释放信息
    printk("Pending GPU VA space destructions: %d\n",
           atomic_read(&va_space->gpu_va_space_deferred_free.num_pending));
    
    printk("=== End UVM VA Space Information ===\n");
}

int register_handler(unsigned long uptr, unsigned long arg, void *wtThread_ptr) { 
    int j;
    uvm_gpu_t *tmp_gpu;
    uvm_parent_gpu_t *parent_gpu = NULL;
    uvm_va_space_t *va_space = NULL;
    struct waitThread *wtThread = (struct waitThread *)wtThread_ptr;
    int ret = 0;
    int gpu_id = 0;
    va_space = g_shared_va_space;
    // print_uvm_va_space_info(va_space);
    if (va_space == NULL) return 0;

    for (j = 0; j < UVM_ID_MAX_GPUS; j++) {
        if (va_space->gpu_va_spaces[j] == NULL) {
            printk("va_space->gpu_va_spaces[%d] is null!\n", j);
            continue;
        }
        tmp_gpu = va_space->gpu_va_spaces[j]->gpu;
        if (!tmp_gpu || *(unsigned long *)&tmp_gpu->parent->uuid != arg) {
            continue;
        }
        spin_lock(&fault_lock);
        parent_gpu = tmp_gpu->parent;
        uvm_gpu_id_t gpu_id_temp;
        gpu_id_temp.val = parent_gpu->id.val;
        gpu_id = uvm_id_gpu_index(gpu_id_temp);
        g_gpu_info.open_cnt++;
        if (g_gpu_info.fault_buffer_hal != NULL && g_gpu_info.fault_buffer_hal != parent_gpu->fault_buffer_hal) {
            printk("ERROR, in register_handler, hal is bad value");
            spin_unlock(&fault_lock);
            ret = -EFAULT;
            goto out;
        } else if (g_gpu_info.fault_buffer_hal == NULL) {
            g_gpu_info.fault_buffer_hal = parent_gpu->fault_buffer_hal;
        }
        if (parent_gpu->fault_buffer_hal->parse_replayable_entry != my_parse_entry) {
            ori_parse_entry = parent_gpu->fault_buffer_hal->parse_replayable_entry;
            parent_gpu->fault_buffer_hal->parse_replayable_entry = my_parse_entry;
        }
        wtThread->va_space = va_space;
        wtThread->devId = gpu_id;
        list_add_tail(&wtThread->list, &wait_list);
        spin_unlock(&fault_lock);
        printk("dedup:register handler success\n");
        break;
    }
out:
    return ret;
}

int check_get_file_private(const char *devname, unsigned long arg, struct file *filp) {
    int i = 0;
    struct file *tmp_filp = NULL;
    struct files_struct *files = NULL;
    int ret = 0;
    files = current->files;
    spin_lock(&files->file_lock);
    for (i = 0; i < NR_OPEN_DEFAULT; i++) {
        tmp_filp = fcheck_files(files, i);
        if (tmp_filp && tmp_filp->f_path.dentry && tmp_filp->f_path.dentry->d_iname) {
            if (!strcmp(tmp_filp->f_path.dentry->d_iname, devname)) {
                unsigned long uptr = atomic_long_read_acquire((atomic_long_t *)&(tmp_filp->private_data));
                uptr &= ~UVM_FD_TYPE_MASK;
                // printk("Found device file: %s\n", devname);
                // printk("File private_data: %lu\n", uptr);
                // printk("File pointer: %px\n", tmp_filp);
                ret = register_handler(uptr, arg, filp->private_data);
                break;
            }
        }
    }
    spin_unlock(&files->file_lock);
    return ret;
}

long dedup_ioctl(struct file *filp, unsigned int cmd, unsigned long arg) {
    if (cmd == CMD_START_USERFAULT) {
        int ret = check_get_file_private("nvidia-uvm", arg, filp);
        return ret;
    } else if (cmd == CMD_CHECK_NVDRIVER) {
        if (arg != MATCH_NV_VERSION) {
            printk("ERROR: mismatched nvidia driver version: %lu, expected: %d\n", arg, MATCH_NV_VERSION);
            return -EFAULT;
        }
        return 0;
    } else if (cmd == CMD_FREE_ADDR) {
        struct waitThread *wtThread = (struct waitThread *)filp->private_data;
        if (wtThread == NULL)
            return 0;
        spin_lock(&fault_lock);
        if (arg == wtThread->last_fault_addr)
            wtThread->last_fault_addr = 0;
        spin_unlock(&fault_lock);
        return 0;
    } else if (cmd == CMD_UPDATE_PAGEFAULT) {
        update_pagefault_args kargs;
        if (copy_from_user(&kargs, (void __user *)arg, sizeof(kargs))) {
            printk("error in copy_from_user\n");
            return -EFAULT;
        }
        update_pagefault(kargs.page_addr, kargs.fault_type, kargs.num_pages);
        return 0;
    } 
    printk("dedup_ioctl error\n");
    return -EFAULT;
}

struct file_operations demo_fops = {
    .owner = THIS_MODULE,
    .read = dedup_read,
    .write = dedup_write,
    .unlocked_ioctl = dedup_ioctl,
    .open = dedup_open,
    .release = dedup_release
};

void dedup_cleanup_module(void)
{
    printk("dedup_cleanup_module\n");
    dev_t devno = MKDEV(DEMO_MAJOR, DEMO_MINOR);

    if (demo_devices) {
        cdev_del(&demo_devices->cdev);
        kfree(demo_devices);
    }
    unregister_chrdev_region(devno, 1);
}

int dedup_init_module(void)
{
    printk("dedup_init_module\n");
    
    int result;
    dev_t dev = 0;

    dev = MKDEV(DEMO_MAJOR, DEMO_MINOR);
    result = register_chrdev_region(dev, 1, "dedup_dev");
    if (result < 0) {
        printk(KERN_WARNING "dedup: can't get major %d\n", DEMO_MAJOR);
        return result;
    }
    demo_devices = kmalloc(sizeof(struct dedup_dev), GFP_KERNEL);
    if (!demo_devices) {
        result = -ENOMEM;
        goto fail;
    }
    memset(demo_devices, 0, sizeof(struct dedup_dev));
    cdev_init(&demo_devices->cdev, &demo_fops);
    demo_devices->cdev.owner = THIS_MODULE;
    demo_devices->cdev.ops = &demo_fops; //将创建的字符设备与file_operations中各函数操作连接起来

    result = cdev_add(&demo_devices->cdev, dev, 1);
    memset(&g_gpu_info, 0, sizeof(struct orion_gpu_info));
    if (result) {
        printk(KERN_NOTICE "error %d adding dedup dev\n", result);
        goto fail;
    }
    return 0;
fail:
    dedup_cleanup_module();
    return result;
}

module_init(dedup_init_module);
module_exit(dedup_cleanup_module);
