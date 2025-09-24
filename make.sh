cd ~/open-gpu-kernel-modules-570/kernel-open
sudo rmmod nvidia-dedup
sudo make NV_KERNEL_MODULES="nvidia-dedup" modules
sudo sudo insmod nvidia-dedup.ko
sudo mknod /dev/dedup_dev c 224 0
sudo chmod 777 /dev/dedup_dev