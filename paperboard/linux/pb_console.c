// ESP-IDF side of the Paperboard text console. All renderer work stays on core 0.
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include <stdio.h>
#include "epd_procedural.h"
#include "terminal.h"
#include "driver/gpio.h"
#include "driver/i2c.h"
#include "esp_timer.h"
static PbTerminal current,shown;
static bool dirty[PB_HEIGHT], batch[PB_HEIGHT];
static QueueHandle_t queue;
struct chunk { unsigned len; uint8_t bytes[128]; };
static void console_task(void* arg) {
    (void)arg;
    TickType_t last=xTaskGetTickCount();
    bool pending=true,failed=false;
    unsigned updates=0;
    for(;;) {
        struct chunk c;
        if(xQueueReceive(queue,&c,pdMS_TO_TICKS(20))==pdTRUE) {
            pb_feed(&current,c.bytes,c.len);pending=true;
        }
        if(!pending || failed || xTaskGetTickCount()-last<pdMS_TO_TICKS(500))continue;
        epd_poweron();
        if(updates && updates%100==0) {
            epd_clear();pb_init(&shown);shown.cursor_visible=false;
        }
        PbRaster r={&current,&shown};pb_dirty_lines(&r,dirty);
        enum EpdDrawError error=EPD_DRAW_SUCCESS;
        // At most 48 active rows fit entirely in the 64-slot internal ring.
        // Each batch completes all stock DU phases before advancing.
        unsigned count=0;
        memset(batch,0,sizeof(batch));
        for (int y=0;y<PB_HEIGHT;++y) {
            if (dirty[y]) {batch[y]=true;++count;}
            if (count==48 || (y==PB_HEIGHT-1 && count)) {
                error=epd_draw_procedural(pb_raster_line,&r,batch,MODE_DU,25);
                if (error) break;
                memset(batch,0,sizeof(batch));count=0;
            }
        }
        epd_poweroff();
        if(error) {
            ESP_LOGE("paperboard","draw failed 0x%x; display stopped until reboot",error);
            failed=true;
        } else {shown=current;++updates;}
        last=xTaskGetTickCount();pending=false;
    }
}
void pb_console_write(const uint8_t* data,size_t len) {
    if(!queue)return;
    while(len) {
        struct chunk c={.len=len>128?128:len};
        memcpy(c.bytes,data,c.len);
        xQueueSend(queue,&c,portMAX_DELAY);
        data+=c.len;len-=c.len;
    }
}
// ---- GT911 touch test (PaperS3) -------------------------------------------------------------
// Adapted from PaperBoyS3 main/touch.c by Wenting Zhang (MIT, as the rest of PaperBoy): pins,
// address probe, 0x814F point records, INT pull-up and bus-reset recovery. Ported to the legacy
// driver/i2c.h API. Test only: prints touches into the panel console; nothing goes to Linux.
#define TP_PORT I2C_NUM_1
#define TP_SDA 41
#define TP_SCL 42
#define TP_INT 48
#define TP_REG_ID 0x8140
#define TP_REG_STATUS 0x814E
#define TP_REG_POINT1 0x814F   // records start here, not 0x8150 (track id byte first)
static uint8_t tp_addr;
static esp_err_t tp_read(uint16_t reg,uint8_t* out,size_t len) {
    const uint8_t r[2]={(uint8_t)(reg>>8),(uint8_t)reg};
    return i2c_master_write_read_device(TP_PORT,tp_addr,r,2,out,len,pdMS_TO_TICKS(100));
}
static esp_err_t tp_write(uint16_t reg,uint8_t v) {
    const uint8_t b[3]={(uint8_t)(reg>>8),(uint8_t)reg,v};
    return i2c_master_write_to_device(TP_PORT,tp_addr,b,3,pdMS_TO_TICKS(100));
}
static void tp_say(const char* s){pb_console_write((const uint8_t*)s,strlen(s));}
static void touch_task(void* arg) {
    (void)arg;
    bool down=false;int lx=-1,ly=-1;int64_t last_move=0;char line[64];
    for(;;) {
        vTaskDelay(pdMS_TO_TICKS(20));
        if(gpio_get_level(TP_INT)!=0 && !down)continue;   // INT low = new sample pending
        uint8_t st=0;
        if(tp_read(TP_REG_STATUS,&st,1)!=ESP_OK){tp_say("\r\n[touch] i2c error\r\n");vTaskDelay(pdMS_TO_TICKS(500));continue;}
        if(!(st&0x80))continue;
        unsigned n=st&0x0F;if(n>5)n=5;
        uint8_t p[8]={0};
        if(n && tp_read(TP_REG_POINT1,p,8)!=ESP_OK){tp_write(TP_REG_STATUS,0);continue;}
        tp_write(TP_REG_STATUS,0);
        int64_t now=esp_timer_get_time();
        if(n) {
            int x=p[1]|((p[2]&0x0F)<<8), y=p[3]|((p[4]&0x0F)<<8);
            int moved=(x-lx)*(x-lx)+(y-ly)*(y-ly);
            if(!down || (moved>64 && now-last_move>200000)) {
                snprintf(line,sizeof(line),"[touch] %s x=%d y=%d n=%u\r\n",down?"move":"down",x,y,n);
                tp_say(line);lx=x;ly=y;last_move=now;
            }
            down=true;
        } else if(down) {
            snprintf(line,sizeof(line),"[touch] up   x=%d y=%d\r\n",lx,ly);tp_say(line);down=false;
        }
    }
}
static void touch_test_init(void) {
    gpio_config_t io={.pin_bit_mask=1ULL<<TP_INT,.mode=GPIO_MODE_INPUT,.pull_up_en=GPIO_PULLUP_ENABLE};
    gpio_config(&io);
    i2c_config_t c={.mode=I2C_MODE_MASTER,.sda_io_num=TP_SDA,.scl_io_num=TP_SCL,
        .sda_pullup_en=GPIO_PULLUP_DISABLE,.scl_pullup_en=GPIO_PULLUP_DISABLE,   // external pull-ups on PCB
        .master.clk_speed=400000};
    char line[64];
    if(i2c_param_config(TP_PORT,&c)!=ESP_OK || i2c_driver_install(TP_PORT,I2C_MODE_MASTER,0,0,0)!=ESP_OK){
        tp_say("touch: i2c init failed\r\n");return;
    }
    static const uint8_t addrs[]={0x5D,0x14};
    uint8_t id[5]={0};
    for(unsigned i=0;i<sizeof(addrs);++i){tp_addr=addrs[i];if(tp_read(TP_REG_ID,id,4)==ESP_OK)break;tp_addr=0;}
    if(!tp_addr){tp_say("touch: GT911 not found\r\n");i2c_driver_delete(TP_PORT);return;}
    for(int i=0;i<4;++i)if(id[i]<32||id[i]>126)id[i]=0;
    snprintf(line,sizeof(line),"touch: GT911 @0x%02X id %s - tap the screen\r\n",tp_addr,(char*)id);tp_say(line);
    configASSERT(xTaskCreatePinnedToCore(touch_task,"touch",3072,NULL,1,NULL,0)==pdPASS);
}
void pb_console_init(void) {
    // Must run on core 0 BEFORE linux_boot takes over core 1. No external-RAM malloc.
    configASSERT(xPortGetCoreID()==0);
    // PaperS3: no software VCOM (fixed in hardware). 5 MHz pixel clock kept from the
    // Paperboard V3 config for stability under Linux PSRAM load; PaperBoy runs 24 MHz.
    epd_init(&m5_papers3,&ED047TC1,EPD_LUT_1K|EPD_FEED_QUEUE_32);
    epd_set_lcd_pixel_clock_MHz(5);
    printf("paperboard v3: core=%d clock=5MHz feed_rows=64 batch_rows=48 prebuffered=1 internal_free=%u\n",
           xPortGetCoreID(), (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    pb_init(&current);pb_init(&shown);shown.cursor_visible=false;
    epd_poweron();epd_clear();epd_poweroff();
    const char* banner="M5Stack PaperS3 / ED047TC1\r\nLinux console: run epd-shell over serial.\r\n\r\n";
    pb_feed(&current,(const uint8_t*)banner,strlen(banner));
    queue=xQueueCreate(8,sizeof(struct chunk));configASSERT(queue);
    configASSERT(xTaskCreatePinnedToCore(console_task,"paperboard",6144,NULL,2,NULL,0)==pdPASS);
    touch_test_init();
}
