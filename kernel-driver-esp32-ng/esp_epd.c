// SPDX-License-Identifier: GPL-2.0-only
// Text stream transport. This is not a framebuffer device.
// Writes go to the core-0 panel console; reads return keys from the on-screen keyboard.
#include <linux/module.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <linux/poll.h>
#include <linux/skbuff.h>
#include <linux/wait.h>
#include "esp.h"
#include "utils.h"
#include "esp_api.h"
#include "esp_if.h"
static DEFINE_MUTEX(epd_lock);
static struct esp_adapter *epd_adapter;
static bool registered;
#define EPD_RX_MAX 64
static struct sk_buff_head epd_rxq;
static DECLARE_WAIT_QUEUE_HEAD(epd_rx_wait);
// Writes are zero-copy: core 0 reads each packet from Linux memory and acks it later. Bound the
// packets in flight so a fast writer (pixel mode) cannot use up memory, and allocate them with
// GFP_KERNEL (process context) instead of esp_alloc_skb's atomic netdev allocation.
#define EPD_TX_MAX 16
static atomic_t epd_inflight=ATOMIC_INIT(0);
static DECLARE_WAIT_QUEUE_HEAD(epd_tx_wait);
static void epd_tx_done(struct sk_buff *skb)
{
    atomic_dec(&epd_inflight);wake_up(&epd_tx_wait);
}
static struct sk_buff *epd_alloc_skb(size_t len)
{
    struct sk_buff *skb=alloc_skb(len+INTERFACE_HEADER_PADDING,GFP_KERNEL);
    u8 off;
    if(!skb)return NULL;
    off=((unsigned long)skb->data)&(SKB_DATA_ADDR_ALIGNMENT-1);
    if(off)skb_reserve(skb,INTERFACE_HEADER_PADDING-off);
    skb->destructor=epd_tx_done;atomic_inc(&epd_inflight);
    return skb;
}
// Called from the esp32-ng RX path with the payload header already pulled and the skb trimmed to
// the payload length: bytes from the on-screen keyboard on core 0.
void esp_epd_rx(struct sk_buff *skb)
{
    if(!skb)return;
    if(!registered||skb_queue_len(&epd_rxq)>=EPD_RX_MAX){dev_kfree_skb_any(skb);return;}
    skb_queue_tail(&epd_rxq,skb);
    wake_up_interruptible(&epd_rx_wait);
}
static ssize_t epd_read(struct file *file,char __user *buf,size_t count,loff_t *pos)
{
    struct sk_buff *skb;
    size_t len;
    int ret;
    if(!count)return 0;
    while(!(skb=skb_dequeue(&epd_rxq))) {
        if(file->f_flags&O_NONBLOCK)return -EAGAIN;
        ret=wait_event_interruptible(epd_rx_wait,!skb_queue_empty(&epd_rxq));
        if(ret)return ret;
    }
    len=min(count,(size_t)skb->len);
    if(copy_to_user(buf,skb->data,len)){dev_kfree_skb_any(skb);return -EFAULT;}
    if(len<skb->len){skb_pull(skb,len);skb_queue_head(&epd_rxq,skb);}
    else dev_kfree_skb_any(skb);
    return len;
}
static __poll_t epd_poll(struct file *file,poll_table *wait)
{
    poll_wait(file,&epd_rx_wait,wait);
    return (skb_queue_empty(&epd_rxq)?0:(EPOLLIN|EPOLLRDNORM))|EPOLLOUT|EPOLLWRNORM;
}
static ssize_t epd_write(struct file *file,const char __user *data,size_t count,loff_t *pos)
{
    struct esp_payload_header *hdr;
    struct sk_buff *skb;
    size_t size;
    u16 pad;
    int ret;
    unsigned retries=0;
    if(!count)return 0;
    count=min_t(size_t,count,512);
    if(mutex_lock_interruptible(&epd_lock))return -ERESTARTSYS;
    if(!epd_adapter || !epd_adapter->if_ops || !epd_adapter->if_ops->write){ret=-ENODEV;goto done;}
    // Wait for room; if core 0 stops acking for 2 s, send anyway rather than hang the writer.
    if(wait_event_interruptible_timeout(epd_tx_wait,atomic_read(&epd_inflight)<EPD_TX_MAX,2*HZ)<0){
        ret=-ERESTARTSYS;goto done;
    }
    pad=sizeof(*hdr);
    pad+=SKB_DATA_ADDR_ALIGNMENT-((count+pad)%SKB_DATA_ADDR_ALIGNMENT);
    size=pad+count;
    skb=epd_alloc_skb(size);
    if(!skb){ret=-ENOMEM;goto done;}
    memset(skb_put(skb,size),0,size);
    hdr=(void*)skb->data;
    hdr->if_type=ESP_EPD_IF;
    hdr->len=cpu_to_le16(count);hdr->offset=cpu_to_le16(pad);
    if(copy_from_user(skb->data+pad,data,count)){
        dev_kfree_skb_any(skb);ret=-EFAULT;goto done;
    }
    if(epd_adapter->capabilities&ESP_CHECKSUM_ENABLED)
        hdr->checksum=cpu_to_le16(compute_checksum(skb->data,size));
    // The shmem backend consumes the passed reference even on queue-full.
    // Retain our own reference so backpressure retries do not lose text.
    for(;;) {
        ret=esp_send_packet(epd_adapter,skb_get(skb));
        if(ret!=-EBUSY)break;
        if(++retries==500){ret=-ETIMEDOUT;break;}
        if(msleep_interruptible(10)){ret=-ERESTARTSYS;break;}
    }
    dev_kfree_skb_any(skb);
    if(!ret)ret=count;
done:
    mutex_unlock(&epd_lock);return ret;
}
static const struct file_operations epd_ops={
    .owner=THIS_MODULE,.write=epd_write,.read=epd_read,.poll=epd_poll,.llseek=no_llseek,
};
static struct miscdevice epd_device={
    .minor=MISC_DYNAMIC_MINOR,.name="epd",.fops=&epd_ops,.mode=0600,
};
int esp_epd_init(struct esp_adapter *adapter)
{
    int ret;
    mutex_lock(&epd_lock);
    skb_queue_head_init(&epd_rxq);
    ret=misc_register(&epd_device);
    if(!ret){epd_adapter=adapter;registered=true;}
    mutex_unlock(&epd_lock);
    return ret;
}
void esp_epd_deinit(void)
{
    mutex_lock(&epd_lock);epd_adapter=NULL;mutex_unlock(&epd_lock);
    if(registered){misc_deregister(&epd_device);registered=false;}
    skb_queue_purge(&epd_rxq);
}
