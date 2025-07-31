cd ~/open-gpu-kernel-modules-525/kernel-open
sudo rmmod nvidia-dedup
sudo make NV_KERNEL_MODULES="nvidia-dedup" modules
sudo sudo insmod nvidia-dedup.ko