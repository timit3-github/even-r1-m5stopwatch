/* SPDX-License-Identifier: BSL-1.0 AND MIT
 * Copyright (c) 2026 even-r1-esp32s3 contributors.
 * Copyright (c) 2026 openCFW contributors. See NOTICE.md and LICENSES. */
#include <stdio.h>
#include <assert.h>
#include <string.h>
#include <inttypes.h>
#include <stdlib.h>
#include <ctype.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_uuid.h"
#include "host/ble_store.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "host/util/util.h"
void ble_store_config_init(void);
#include "r1_config.h"
#include "r1_ch1.h"
#include "r1_wire.h"
#include "r1_legacy.h"
#include "r1_inputs.h"
#include "r1_input_queue.h"
#include "r1_haptic.h"
#include "r1_battery.h"
#include "r1_usb_power.h"
#include "r1_i2c.h"
#include "r1_touch.h"
#include "r1_idle.h"
#include "r1_power.h"
#if !CONFIG_PM_ENABLE || !CONFIG_FREERTOS_USE_TICKLESS_IDLE || !CONFIG_BT_CTRL_MODEM_SLEEP || !CONFIG_BT_CTRL_MAIN_XTAL_PU_DURING_LIGHT_SLEEP || !CONFIG_BT_CTRL_LPCLK_SEL_MAIN_XTAL || !CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION
#error "Power management needs a fresh sdkconfig using sdkconfig.defaults; see docs/BUILD.md"
#endif
#if CONFIG_BT_NIMBLE_SVC_GAP_PPCP_MIN_CONN_INTERVAL || CONFIG_BT_NIMBLE_SVC_GAP_PPCP_MAX_CONN_INTERVAL || CONFIG_BT_NIMBLE_SVC_GAP_PPCP_SLAVE_LATENCY || CONFIG_BT_NIMBLE_SVC_GAP_PPCP_SUPERVISION_TMO
#error "R1 v0.2.2 needs all four GAP PPCP settings zero. Run: python tools/configure_gatt_layout.py sdkconfig"
#endif
static const char *TAG="R1TEST";
_Static_assert(R1_IDLE_HOST_POLL_MS>=20,"standby host period must be >=20ms");
_Static_assert(R1_IDLE_TIMEOUT_MS<INT32_MAX,"idle timeout must be below half of the 32-bit clock range");
#define UUID(n) BLE_UUID128_INIT(0x1f,0x9d,0x32,0xf7,0xf1,0x3a,0x65,0x8e,0x03,0x45,0x05,0x4f,n,0x00,0xe8,0xba)
static const ble_uuid128_t service_uuid=UUID(1), rx1_uuid=UUID(0x10), tx1_uuid=UUID(0x11),rx2_uuid=UUID(0x12),tx2_uuid=UUID(0x13);
static uint16_t rx1_handle,tx1_handle,rx2_handle,tx2_handle;
static uint8_t own_addr_type;
static char device_name[24];
static uint8_t identity_addr[6];
static uint16_t notification_serial;
static nvs_handle_t settings;
static bool touch_user_enabled=true;
static bool touch_preference_saved=true;
static uint8_t sending_source;
static bool sending_repeat;
static bool g1_hold_queued,touch_hold_queued;
static uint32_t last_nav_sent_ms,last_swipe_sent_ms;
static void cancel_physical_inputs(unsigned sources,bool repeats_only);
static void reset_physical_inputs(void);
static QueueHandle_t input_queue;
static struct ble_npl_callout ticker;
static uint8_t targets[12];
static bool source_enabled=true;
static uint32_t last_touch_tick;
static int selected_conn=-1;
static int64_t now_ms(void);
static struct r1_idle user_idle;
static bool waiting_snapshot;
static struct ble_npl_event host_work;
static bool host_work_ready;
struct button_edge { int pin; bool down; uint32_t ms; };
static QueueHandle_t button_edges;
static TaskHandle_t button_wake_task;
static unsigned button_edge_overflow;
static uint32_t disconnect_count;
static uint32_t glasses_disconnect_count,host_reset_count;
static uint32_t button_sample_ms;
static esp_pm_lock_handle_t button_awake_lock;
static bool button_awake_locked;
static void tick(struct ble_npl_event *ev);
bool r1_power_waiting(void) {return __atomic_load_n(&waiting_snapshot,__ATOMIC_ACQUIRE);}
static void request_host_work(void) {
 if(__atomic_load_n(&host_work_ready,__ATOMIC_ACQUIRE))
  ble_npl_eventq_put(nimble_port_get_dflt_eventq(),&host_work);
}
static void button_wake_relay(void *arg) {
 (void)arg;
 for(;;) {ulTaskNotifyTake(pdTRUE,portMAX_DELAY);request_host_work();}
}
static void button_isr(void *arg) {
 int pin=(int)(uintptr_t)arg;
 /* Level wake and digital IRQ share a trigger register. Mask before posting
    to avoid an interrupt storm; the host rearms for the opposite level. */
 gpio_intr_disable(pin);
 struct button_edge edge={.pin=pin,.down=!gpio_get_level(pin),.ms=(uint32_t)(esp_timer_get_time()/1000)};
 BaseType_t woken=pdFALSE;
 if(xQueueSendFromISR(button_edges,&edge,&woken)!=pdTRUE)
  __atomic_store_n(&button_edge_overflow,1,__ATOMIC_RELAXED);
 vTaskNotifyGiveFromISR(button_wake_task,&woken);
 if(woken) portYIELD_FROM_ISR();
}
static void enable_button_wakeup(int pin) {
 ESP_ERROR_CHECK(gpio_isr_handler_add(pin,button_isr,(void *)(uintptr_t)pin));
 ESP_ERROR_CHECK(gpio_set_intr_type(pin,GPIO_INTR_LOW_LEVEL));
 ESP_ERROR_CHECK(gpio_wakeup_enable(pin,GPIO_INTR_LOW_LEVEL));
 ESP_ERROR_CHECK(gpio_intr_enable(pin));
}
static void rearm_button(int pin,bool down) {
 ESP_ERROR_CHECK(gpio_set_intr_type(pin,down?GPIO_INTR_HIGH_LEVEL:GPIO_INTR_LOW_LEVEL));
 ESP_ERROR_CHECK(gpio_intr_enable(pin));
}
#if R1_BUTTON_GPIO >= 0
static struct r1_button board_button;
#endif
#if R1_NAV_BUTTON_GPIO >= 0
static struct r1_button nav_button;
#endif
#if R1_BUTTON_GPIO >= 0 || R1_NAV_BUTTON_GPIO >= 0 || R1_TOUCH_ENABLED
static struct r1_input_queue button_pending;
#endif
#if R1_TOUCH_ENABLED && R1_BUTTON_GPIO >= 0 && R1_NAV_BUTTON_GPIO >= 0
static struct r1_chord touch_chord;
_Static_assert(R1_TOUCH_TOGGLE_WINDOW_MS<R1_BUTTON_HOLD_MS &&
 R1_TOUCH_TOGGLE_WINDOW_MS<R1_BUTTON_FOLLOWUP_HOLD_MS &&
 R1_TOUCH_TOGGLE_WINDOW_MS<R1_NAV_BUTTON_HOLD_MS &&
 R1_TOUCH_TOGGLE_WINDOW_MS<R1_NAV_BUTTON_FOLLOWUP_HOLD_MS,
 "chord window must be shorter than every individual hold threshold");
#endif
#if R1_TOUCH_ENABLED
static struct r1_touch_gesture touch_gesture;
#endif
#if R1_ENCODER_A_GPIO >= 0 && R1_ENCODER_B_GPIO >= 0
static QueueHandle_t encoder_queue;
static struct r1_encoder board_encoder;
static int pending_encoder;
static volatile unsigned encoder_overflow;
static uint8_t encoder_phase(void) {
 return (gpio_get_level(R1_ENCODER_A_GPIO)<<1)|gpio_get_level(R1_ENCODER_B_GPIO);
}
static void encoder_isr(void *arg) {
 (void)arg;uint8_t phase=encoder_phase();BaseType_t woken=pdFALSE;
 if(xQueueSendFromISR(encoder_queue,&phase,&woken)!=pdTRUE)
  __atomic_store_n(&encoder_overflow,1,__ATOMIC_RELAXED);
 if(woken) portYIELD_FROM_ISR();
}
#endif
static void board_output(int pin,int level) {
 if(pin<0) return;
 ESP_ERROR_CHECK(gpio_set_level(pin,level));
 gpio_config_t cfg={.pin_bit_mask=1ULL<<pin,.mode=GPIO_MODE_OUTPUT};
 ESP_ERROR_CHECK(gpio_config(&cfg));
}
static void board_inputs_init(void) {
 board_output(R1_POWER_HOLD_GPIO,1);
 board_output(R1_DISPLAY_BACKLIGHT_GPIO,0);
 button_edges=xQueueCreate(32,sizeof(struct button_edge));assert(button_edges);
 assert(xTaskCreate(button_wake_relay,"r1_button_wake",2048,NULL,2,&button_wake_task)==pdPASS);
 int isr_rc=gpio_install_isr_service(0);
 if(isr_rc!=ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(isr_rc);
#if R1_BUTTON_GPIO >= 0
 gpio_config_t button={.pin_bit_mask=1ULL<<R1_BUTTON_GPIO,.mode=GPIO_MODE_INPUT,.pull_up_en=GPIO_PULLUP_ENABLE};
 ESP_ERROR_CHECK(gpio_config(&button));
 r1_button_init(&board_button,!gpio_get_level(R1_BUTTON_GPIO),(uint32_t)now_ms());
 enable_button_wakeup(R1_BUTTON_GPIO);
#endif
#if R1_NAV_BUTTON_GPIO >= 0
 gpio_config_t nav={.pin_bit_mask=1ULL<<R1_NAV_BUTTON_GPIO,.mode=GPIO_MODE_INPUT,.pull_up_en=GPIO_PULLUP_ENABLE};
 ESP_ERROR_CHECK(gpio_config(&nav));
 r1_button_init(&nav_button,!gpio_get_level(R1_NAV_BUTTON_GPIO),(uint32_t)now_ms());
 enable_button_wakeup(R1_NAV_BUTTON_GPIO);
#endif
#if R1_ENCODER_A_GPIO >= 0 && R1_ENCODER_B_GPIO >= 0
 _Static_assert(R1_ENCODER_EDGES_PER_STEP>0 && R1_ENCODER_EDGES_PER_STEP<=4,"Encoder edges must be 1..4");
 encoder_queue=xQueueCreate(128,sizeof(uint8_t));assert(encoder_queue);
 gpio_config_t encoder={.pin_bit_mask=(1ULL<<R1_ENCODER_A_GPIO)|(1ULL<<R1_ENCODER_B_GPIO),.mode=GPIO_MODE_INPUT,.pull_up_en=GPIO_PULLUP_ENABLE};
 ESP_ERROR_CHECK(gpio_config(&encoder));
 r1_encoder_init(&board_encoder,encoder_phase());
 int rc=gpio_install_isr_service(0);
 if(rc!=ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(rc);
 ESP_ERROR_CHECK(gpio_isr_handler_add(R1_ENCODER_A_GPIO,encoder_isr,NULL));
 ESP_ERROR_CHECK(gpio_isr_handler_add(R1_ENCODER_B_GPIO,encoder_isr,NULL));
 ESP_ERROR_CHECK(gpio_set_intr_type(R1_ENCODER_A_GPIO,GPIO_INTR_ANYEDGE));
 ESP_ERROR_CHECK(gpio_set_intr_type(R1_ENCODER_B_GPIO,GPIO_INTR_ANYEDGE));
 ESP_ERROR_CHECK(gpio_intr_enable(R1_ENCODER_A_GPIO));
 ESP_ERROR_CHECK(gpio_intr_enable(R1_ENCODER_B_GPIO));
#endif
#if R1_TOUCH_ENABLED && R1_BUTTON_GPIO >= 0 && R1_NAV_BUTTON_GPIO >= 0
 r1_chord_init(&touch_chord,(!gpio_get_level(R1_BUTTON_GPIO))|
    ((!gpio_get_level(R1_NAV_BUTTON_GPIO))<<1),(uint32_t)now_ms());
#endif
 ESP_LOGI(TAG,"BOARD_INPUTS button=%d nav_button=%d encoder_a=%d encoder_b=%d edges=%d reverse=%d",R1_BUTTON_GPIO,R1_NAV_BUTTON_GPIO,R1_ENCODER_A_GPIO,R1_ENCODER_B_GPIO,R1_ENCODER_EDGES_PER_STEP,R1_ENCODER_REVERSE);
 ESP_ERROR_CHECK(esp_sleep_enable_gpio_wakeup());
}
struct console_command { char text[540]; };
struct link {
 bool used,notify2,phone,glasses,encrypted,phone_auth_pending;
 struct r1_ch1 ch1;
 bool touch_enabled,initial_state_pending;
 uint8_t peer[6],peer_type,glasses_status;
 uint16_t handle; uint32_t generation;
 int64_t last_rx_ms,auth_due_ms;
 struct r1_rx rx;
};
static struct link links[3];
static bool compat_enabled=true;
static enum r1_ch1_route ch1_route(const struct link *l) {
 int target=(compat_enabled && !l->ch1.subscribed) ? r1_target_match(targets,l->peer) : -1;
 return r1_ch1_route(&l->ch1,compat_enabled,l->glasses && !l->phone,l->notify2,target);
}
static bool gesture_ready(const struct link *l) {
 return l->used && l->glasses && l->touch_enabled && source_enabled &&
        (selected_conn<0 || selected_conn==l->handle) && ch1_route(l)!=R1_CH1_BLOCKED;
}
static const char *route_name(enum r1_ch1_route route) {
 return route==R1_CH1_COMPAT?"compat":route==R1_CH1_SUBSCRIBED?"subscribed":"blocked";
}
static void log_route(const struct link *l) {
 ESP_LOGI(TAG,"G2_ROUTE conn=%u enabled=%d ch1=%d cccd_seen=%d seen88=%d seen85=%d target=%d route=%s ready=%d",
          l->handle,compat_enabled,l->ch1.subscribed,l->ch1.cccd_seen,l->ch1.pair_seen,l->ch1.touch_seen,
          r1_target_match(targets,l->peer),route_name(ch1_route(l)),gesture_ready(l));
}
#if R1_G2_DIAG
static void diag_status(void) {
 ESP_LOGI(TAG,"G2_DIAG firmware=%s enabled=%d",R1_FIRMWARE_VERSION,compat_enabled);
 for(unsigned i=0;i<3;i++) if(links[i].used && links[i].glasses) log_route(&links[i]);
}
#endif
static uint32_t next_generation;
struct tx_packet { uint16_t conn,attr; uint32_t generation; uint8_t len,retries,source; bool repeat; int64_t queued_ms; uint8_t bytes[244]; };
static struct tx_packet tx_queue[32];
static unsigned tx_head,tx_count;
static void advertise(void);
static int gap_event(struct ble_gap_event *,void *);
static struct link *find_link(uint16_t h) {
 for(unsigned i=0;i<3;i++) if(links[i].used && links[i].handle==h) return &links[i];
 return NULL;
}
static int64_t now_ms(void) { return esp_timer_get_time()/1000; }
static bool assign_role(struct link *l,bool phone) {
 if((phone && l->glasses) || (!phone && l->phone)) {
  ESP_LOGW(TAG,"ROLE_CONFLICT conn=%u",l->handle);return false;
 }
 for(unsigned i=0;i<3;i++) if(links[i].used && &links[i]!=l &&
   (phone?links[i].phone:links[i].glasses)) {
  ESP_LOGW(TAG,"ROLE_OCCUPIED conn=%u owner=%u role=%s",l->handle,links[i].handle,phone?"phone":"glasses");return false;
 }
 bool changed=phone?!l->phone:!l->glasses;
 if(phone) l->phone=true;else l->glasses=true;
 if(changed) ESP_LOGI(TAG,"ROLE conn=%u role=%s",l->handle,phone?"phone":"glasses");
 return true;
}
static void log_bytes(const char *label,uint16_t conn,const uint8_t *p,size_t n) {
 ESP_LOGI(TAG,"%s conn=%u len=%u",label,conn,(unsigned)n);
 ESP_LOG_BUFFER_HEX_LEVEL(TAG,p,n,ESP_LOG_INFO);
}
/* All link/protocol/TX state is owned by the NimBLE host thread. */
static bool queue_packet(struct link *l,uint16_t attr,const uint8_t *p,size_t n) {
 if(!n || n>244 || tx_count==32) { ESP_LOGW(TAG,"TX_QUEUE_FULL_OR_OVERSIZE"); return false; }
 struct tx_packet *t=&tx_queue[(tx_head+tx_count)%32];
 *t=(struct tx_packet){.conn=l->handle,.attr=attr,.generation=l->generation,.len=n,.queued_ms=now_ms(),
   .source=sending_source,.repeat=sending_repeat};
 memcpy(t->bytes,p,n);tx_count++;request_host_work();return true;
}
static void reply(struct link *l,const struct r1_model *req,uint8_t status,const uint8_t *p,size_t n) {
 if(!l->notify2) { ESP_LOGW(TAG,"NO_EUS_SUBSCRIPTION conn=%u",l->handle);return; }
 uint8_t logical[256],frag[244];
 size_t len=r1_encode(req,status,p,n,logical,sizeof(logical));
 if(!len) { ESP_LOGE(TAG,"MODEL_ENCODE_FAILED"); return; }
 if(tx_count+len/239+1>32) {ESP_LOGW(TAG,"TX_MODEL_QUEUE_FULL");return;}
 for(size_t i=0;i<=len/239;i++) {
  size_t f=r1_fragment(logical,len,i,frag,sizeof(frag));
  if(!queue_packet(l,tx2_handle,frag,f)) break;
 }
}
static void status_notify(struct link *l) {
 struct r1_model m={.module=1,.serial=notification_serial++,.command=0,.subcommand=1};
 uint8_t p[7]={r1_battery_get().percent,2,1,0,0,0,0};reply(l,&m,2,p,sizeof(p));
}
static bool save_blob(const char *key,const uint8_t *p,size_t n) {
 esp_err_t e=nvs_set_blob(settings,key,p,n);
 if(e==ESP_OK) e=nvs_commit(settings);
 if(e!=ESP_OK) ESP_LOGE(TAG,"NVS_SAVE key=%s error=%s",key,esp_err_to_name(e));
 return e==ESP_OK;
}
static void dispatch(struct link *l,const struct r1_model *m) {
 const char *checksum=m->checksum_scheme==R1_CHECKSUM_MODEL_MODBUS?"MODEL_MODBUS":
   m->checksum_scheme==R1_CHECKSUM_COMPACT_CCITT?"COMPACT_CCITT":"AMBIGUOUS";
 ESP_LOGI(TAG,"MODEL_CHECKSUM conn=%u scheme=%s",l->handle,checksum);
 ESP_LOGI(TAG,"MODEL conn=%u module=%u version=%u cmd=%02x sub=%02x seq=%u status=%02x payload=%u",l->handle,m->module,m->module_version,m->command,m->subcommand,m->serial,m->status,(unsigned)m->payload_len);
 const uint8_t *p=m->payload;size_t n=m->payload_len;
 /* Result-code numbers beyond success have not been recovered. Unknown
    commands are logged, never ACKed as if implemented. */
 if(m->module!=1 || m->command!=0) { ESP_LOGW(TAG,"UNSUPPORTED_MODULE_OR_COMMAND");return; }
 if(m->subcommand!=8 && !l->phone) {ESP_LOGW(TAG,"PHONE_ROLE_REQUIRED conn=%u",l->handle);return;}
 switch(m->subcommand) {
 case 8: {
  if(n!=1 || p[0]!=1) { ESP_LOGW(TAG,"UNSUPPORTED_PAIR_ROLE");return; }
  if(!assign_role(l,true)) return;
  int rc=ble_gap_security_initiate(l->handle);
  ESP_LOGI(TAG,"PAIR_PHONE security_initiate=%d",rc);
  const uint8_t ok=0;reply(l,m,3,&ok,1);
  l->phone_auth_pending=true;l->auth_due_ms=now_ms()+100;
  advertise();break;
 }
 case 1: {
  uint8_t pstatus[7]={r1_battery_get().percent,2,1,0,0,0,0};
  reply(l,m,3,pstatus,sizeof(pstatus));break;
 }
 case 2: {
  uint8_t info[32]={0};
  memcpy(info,R1_APP_VERSION,strlen(R1_APP_VERSION));
  memcpy(info+16,R1_HW_VERSION,strlen(R1_HW_VERSION));
  reply(l,m,3,info,sizeof(info));break;
 }
 case 3: { const uint8_t wear=1;reply(l,m,3,&wear,1);break; }
 case 0x10: reply(l,m,3,(const uint8_t *)R1_SERIAL,15);break;
 case 4: if(n==12) {if(save_blob("user",p,n)) reply(l,m,3,NULL,0);} else ESP_LOGW(TAG,"BAD_USER_LENGTH");break;
 case 5: if(n==6) {if(save_blob("clock",p,n)) reply(l,m,3,NULL,0);} else ESP_LOGW(TAG,"BAD_TIME_LENGTH");break;
 case 7:
  if(n!=2) {ESP_LOGW(TAG,"BAD_TOUCH_LENGTH");break;}
  ESP_LOGI(TAG,"TOUCH_SWITCH selector=%u value=%u",p[0],p[1]);
  if(p[0]==2) source_enabled=p[1]!=0;
  reply(l,m,3,NULL,0);break;
 case 0x0a:
  if(n!=12) {ESP_LOGW(TAG,"BAD_ADVSTART_LENGTH expected=12");break;}
  reply(l,m,3,NULL,0);
  if(save_blob("targets",p,n)) memcpy(targets,p,n);
  log_bytes("ADVSTART_PEERS",l->handle,p,n);
  for(unsigned i=0;i<3;i++) if(links[i].used && links[i].glasses)
   ESP_LOGI(TAG,"TARGET_MATCH conn=%u result=%d",links[i].handle,r1_target_match(targets,links[i].peer));
  advertise();break;
 case 0x0e: case 0x0f: {
  const char *key=m->subcommand==0x0e?"health":"system";
  /* Old stock settings use status bit 1 as SET, not payload presence. */
  if((m->status&2) && n==12) {if(save_blob(key,p,n)) reply(l,m,3,NULL,0);}
  else if(!(m->status&2) && n==0) {uint8_t record[12]={0};size_t size=sizeof(record);nvs_get_blob(settings,key,record,&size);reply(l,m,3,record,sizeof(record));}
  else {ESP_LOGW(TAG,"BAD_SETTINGS_LENGTH");}
  break;
 }
 case 0x7e: ESP_LOGI(TAG,"PACKET_ACK");break;
 case 0x7f: reply(l,m,3,NULL,0);break;
 case 0x82:
  /* Reset only emulated peer targets; transport bonds require explicit local
     reset from the monitor, so accidental writes do not erase them. */
  if(n==1) {nvs_erase_key(settings,"targets");nvs_commit(settings);memset(targets,0,sizeof(targets));reply(l,m,3,NULL,0);advertise();}
  break;
 default: ESP_LOGW(TAG,"UNIMPLEMENTED_SYSTEM_SUBCOMMAND=%02x",m->subcommand);break;
 }
}
static void glasses_battery(struct link *l) {
 /* Charge detection is not implemented; keep the existing boolean zero. */
 const uint8_t p[6]={0,9,0x8b,0,r1_battery_get().percent,0};
 queue_packet(l,tx1_handle,p,sizeof(p));
}
static void glasses_state(struct link *l) {
 if(ch1_route(l)==R1_CH1_BLOCKED) {l->initial_state_pending=true;return;}
 /* Legacy byte 5 is charging boolean, unlike the EUS state enum. */
 const uint8_t wear[5]={0,9,0x8c,0,1};
 if(tx_count>30) {l->initial_state_pending=true;return;}
 glasses_battery(l);
 queue_packet(l,tx1_handle,wear,sizeof(wear));l->initial_state_pending=false;
}
static void legacy_dispatch(struct link *l,const uint8_t *p,size_t n) {
 struct r1_legacy_plan plan;
 if(!r1_legacy_parse(p,n,&plan)) {ESP_LOGW(TAG,"LEGACY_MALFORMED conn=%u",l->handle);return;}
 if(plan.action==R1_LEGACY_UNSUPPORTED) {ESP_LOGW(TAG,"LEGACY_UNIMPLEMENTED opcode=%02x",p[2]);return;}
 if(l->phone) {ESP_LOGW(TAG,"LEGACY_ON_PHONE conn=%u",l->handle);return;}
 int match=r1_target_match(targets,l->peer);
 if(!r1_power_waiting() || plan.action!=R1_LEGACY_HEARTBEAT)
  ESP_LOGI(TAG,"LEGACY conn=%u opcode=%02x target=%d",l->handle,p[2],match);
#if R1_STRICT_TARGET_MATCH
 if(match==-2) {ESP_LOGW(TAG,"TARGET_REJECTED conn=%u",l->handle);return;}
#endif
 if(!assign_role(l,false)) return;
 bool first_setup=r1_ch1_observe(&l->ch1,plan.action);
 if(plan.action==R1_LEGACY_PAIR_GLASSES) {
  ESP_LOGI(TAG,"G2_PAIR_ROLE_EVENT conn=%u (no synthetic 0x88 reply)",l->handle);
  log_route(l);
  if(first_setup || l->ch1.subscribed) glasses_state(l);
  advertise();return;
 }
 if(plan.action==R1_LEGACY_TOUCH_ENABLE) {
  l->touch_enabled=plan.enabled;
  ESP_LOGI(TAG,"G2_TOUCH conn=%u enabled=%d",l->handle,l->touch_enabled);
  log_route(l);
  /* Some reconnects start with 0x85. Queue its ACK first, then send
     battery/wear once from tick, even if targets arrive later. */
  if(first_setup && !l->ch1.subscribed) l->initial_state_pending=true;
 } else if(plan.action==R1_LEGACY_HOLD_TIME) {
  ESP_LOGI(TAG,"G2_HOLD_TIME wire_be=%u (GPIO threshold remains 700ms)",plan.hold_time_be);
 } else if(plan.action==R1_LEGACY_GLASSES_STATUS) l->glasses_status=plan.glasses_status;
 if(ch1_route(l)!=R1_CH1_BLOCKED) queue_packet(l,tx1_handle,plan.response,plan.response_len);
 else ESP_LOGW(TAG,"NO_LEGACY_SUBSCRIPTION conn=%u",l->handle);
 advertise();
}
static int gatt_access(uint16_t conn,uint16_t attr,struct ble_gatt_access_ctxt *ctx,void *arg) {
 (void)attr;
 request_host_work();
 unsigned channel=(uintptr_t)arg;
 if(ctx->op!=BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_READ_NOT_PERMITTED;
 struct link *l=find_link(conn);if(!l) return BLE_ATT_ERR_UNLIKELY;
 uint8_t data[244];uint16_t len;
 if(OS_MBUF_PKTLEN(ctx->om)>sizeof(data) || ble_hs_mbuf_to_flat(ctx->om,data,sizeof(data),&len)) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
 if(!r1_power_waiting()) log_bytes(channel==1?"RX_CH1":"RX_CH2",conn,data,len);
 if(channel==1) {
  legacy_dispatch(l,data,len);
  return 0;
 }
 int64_t now=esp_timer_get_time()/1000;
 if(l->rx.active && now-l->last_rx_ms>R1_REASSEMBLY_TIMEOUT_MS) {memset(&l->rx,0,sizeof(l->rx));ESP_LOGW(TAG,"RX_TIMEOUT");}
 l->last_rx_ms=now;
 int result=r1_receive(&l->rx,data,len);
 if(result<0) {ESP_LOGW(TAG,"REJECTED_EUS_FRAGMENT_OR_CRC");return 0;}
 if(result==1) {
  struct r1_model m;
  if(r1_decode(l->rx.data,l->rx.used,&m)) dispatch(l,&m);
  else {
   ESP_LOGW(TAG,"REJECTED_MODEL_OR_CRC");
   if(l->rx.used>=12) {
    const uint8_t *p=l->rx.data;
    ESP_LOGW(TAG,"MODEL_CRC received=%04x compact=%04x modbus=%04x",p[10]|p[11]<<8,r1_phone_checksum(p,l->rx.used),r1_model_modbus(p,l->rx.used));
   }
   log_bytes("BAD_MODEL",conn,l->rx.data,l->rx.used);
  }
 }
 return 0;
}
static const struct ble_gatt_svc_def services[]={
 {.type=BLE_GATT_SVC_TYPE_PRIMARY,.uuid=&service_uuid.u,
  .characteristics=(struct ble_gatt_chr_def[]){
   {.uuid=&rx1_uuid.u,.access_cb=gatt_access,.arg=(void *)1,.flags=BLE_GATT_CHR_F_WRITE_NO_RSP,.val_handle=&rx1_handle},
   {.uuid=&tx1_uuid.u,.access_cb=gatt_access,.flags=BLE_GATT_CHR_F_NOTIFY,.val_handle=&tx1_handle},
   {.uuid=&rx2_uuid.u,.access_cb=gatt_access,.arg=(void *)2,.flags=BLE_GATT_CHR_F_WRITE_NO_RSP,.val_handle=&rx2_handle},
   {.uuid=&tx2_uuid.u,.access_cb=gatt_access,.flags=BLE_GATT_CHR_F_NOTIFY,.val_handle=&tx2_handle},
   {0}}}, {0}};
static void gatt_register(struct ble_gatt_register_ctxt *ctx,void *arg) {
 (void)arg;
 char uuid[BLE_UUID_STR_LEN];
 switch(ctx->op) {
 case BLE_GATT_REGISTER_OP_SVC:
  ESP_LOGI(TAG,"GATT_SVC handle=%04x uuid=%s",ctx->svc.handle,ble_uuid_to_str(ctx->svc.svc_def->uuid,uuid));break;
 case BLE_GATT_REGISTER_OP_CHR:
  ESP_LOGI(TAG,"GATT_CHR def=%04x value=%04x uuid=%s",ctx->chr.def_handle,ctx->chr.val_handle,ble_uuid_to_str(ctx->chr.chr_def->uuid,uuid));break;
 case BLE_GATT_REGISTER_OP_DSC:
  ESP_LOGI(TAG,"GATT_DSC handle=%04x uuid=%s",ctx->dsc.handle,ble_uuid_to_str(ctx->dsc.dsc_def->uuid,uuid));break;
 default:break;
 }
}
static void advertise(void) {
 unsigned count=0;for(unsigned i=0;i<3;i++) count+=links[i].used;
 bool phone=false,glass=false;
 for(unsigned i=0;i<3;i++) if(links[i].used) {phone|=links[i].phone;glass|=links[i].glasses;}
 if(count==3 || (phone && glass)) {
  if(ble_gap_adv_active()) {int rc=ble_gap_adv_stop();ESP_LOGI(TAG,"ADV_STOP roles_complete=%d rc=%d",phone&&glass,rc);}
  return;
 }
 if(ble_gap_adv_active()) return;
 struct ble_hs_adv_fields adv={0},scan={0};
 adv.flags=BLE_HS_ADV_F_DISC_GEN|BLE_HS_ADV_F_BREDR_UNSUP;
 adv.name=(uint8_t *)device_name;adv.name_len=strlen(device_name);adv.name_is_complete=1;
 adv.appearance=0x0240;adv.appearance_is_present=1;
 /* 0x5245 company + 6-byte LE identity + 15-byte emulated serial. */
 uint8_t manufacturer[23]={0x45,0x52};memcpy(manufacturer+2,identity_addr,6);memcpy(manufacturer+8,R1_SERIAL,15);
 scan.mfg_data=manufacturer;scan.mfg_data_len=sizeof(manufacturer);
 int rc=ble_gap_adv_set_fields(&adv);if(!rc) rc=ble_gap_adv_rsp_set_fields(&scan);
 if(rc) {ESP_LOGE(TAG,"ADV_FIELDS rc=%d",rc);return;}
 struct ble_gap_adv_params params={0};params.conn_mode=BLE_GAP_CONN_MODE_UND;params.disc_mode=BLE_GAP_DISC_MODE_GEN;params.itvl_min=0xa0;params.itvl_max=0xa0;
 rc=ble_gap_adv_start(own_addr_type,NULL,BLE_HS_FOREVER,&params,gap_event,NULL);
 ESP_LOGI(TAG,"ADVERTISING name=%s links=%u rc=%d",device_name,count,rc);
}
static int gap_event(struct ble_gap_event *event,void *arg) {
 (void)arg;
 request_host_work();
 switch(event->type) {
 case BLE_GAP_EVENT_CONNECT:
  if(!event->connect.status) {
   for(unsigned i=0;i<3;i++) if(!links[i].used) {
    memset(&links[i],0,sizeof(links[i]));links[i].used=true;links[i].touch_enabled=true;links[i].handle=event->connect.conn_handle;links[i].generation=++next_generation;
    struct ble_gap_conn_desc d;
    if(!ble_gap_conn_find(links[i].handle,&d)) {
     memcpy(links[i].peer,d.peer_id_addr.val,6);links[i].peer_type=d.peer_id_addr.type;
     links[i].encrypted=d.sec_state.encrypted;
     log_bytes("CONNECTED_PEER_LE",links[i].handle,d.peer_id_addr.val,6);
     log_bytes("CONNECTED_PEER_OTA_LE",links[i].handle,d.peer_ota_addr.val,6);
     ESP_LOGI(TAG,"PEER_TYPE conn=%u type=%u interval=%u latency=%u timeout=%u",links[i].handle,d.peer_id_addr.type,d.conn_itvl,d.conn_latency,d.supervision_timeout);
    }
    /* ESP-IDF's GATT client depends on the central role. Keep this emulator
       peripheral-only, as stock, and answer the peer's MTU exchange instead. */
    ESP_LOGI(TAG,"MTU_WAIT_PEER conn=%u preferred=247",links[i].handle);
    ESP_LOGI(TAG,"CONNECTED conn=%u",links[i].handle);break;
   }
  } else ESP_LOGW(TAG,"CONNECT_FAILED status=%d",event->connect.status);
  advertise();return 0;
 case BLE_GAP_EVENT_DISCONNECT: {
  disconnect_count++;
  uint16_t h=event->disconnect.conn.conn_handle;ESP_LOGI(TAG,"DISCONNECTED conn=%u reason=%d",h,event->disconnect.reason);
  struct link *l=find_link(h);
  if(l && l->glasses) {glasses_disconnect_count++;reset_physical_inputs();}
  if(l) memset(l,0,sizeof(*l));
  if(selected_conn==h) selected_conn=-1;
  advertise();return 0;
 }
 case BLE_GAP_EVENT_SUBSCRIBE: {
  struct link *l=find_link(event->subscribe.conn_handle);
  if(l) {
   if(event->subscribe.attr_handle==tx1_handle) {
    /* A late real subscription still deserves the normal initial state. */
    if(event->subscribe.cur_notify && ch1_route(l)==R1_CH1_COMPAT)
     l->initial_state_pending=true;
    r1_ch1_subscription(&l->ch1,event->subscribe.cur_notify);
#if R1_G2_DIAG
    ESP_LOGI(TAG,"G2_CCCD conn=%u reason=%u prev=%d cur=%d",l->handle,
             event->subscribe.reason,event->subscribe.prev_notify,event->subscribe.cur_notify);
#endif
    /* Stock BAE8 group-A CCCD events assign the glasses role. */
    int match=r1_target_match(targets,l->peer);
    if(!R1_STRICT_TARGET_MATCH || match!=-2) {
     if(assign_role(l,false)) ESP_LOGI(TAG,"CCCD_GLASSES_ROLE_EVENT conn=%u target=%d",l->handle,match);
    } else ESP_LOGW(TAG,"CCCD_TARGET_REJECTED conn=%u",l->handle);
   }
   if(event->subscribe.attr_handle==tx2_handle) l->notify2=event->subscribe.cur_notify;
   ESP_LOGI(TAG,"SUBSCRIBE conn=%u ch1=%d ch2=%d",l->handle,l->ch1.subscribed,l->notify2);
   advertise();
  } return 0;
 }
#if R1_G2_DIAG
 case BLE_GAP_EVENT_NOTIFY_TX:
  if(event->notify_tx.attr_handle==tx1_handle)
   ESP_LOGI(TAG,"G2_NOTIFY_TX conn=%u status=%d",event->notify_tx.conn_handle,event->notify_tx.status);
  return 0;
#endif
 case BLE_GAP_EVENT_ENC_CHANGE: {
  struct ble_gap_conn_desc d;
  if(!ble_gap_conn_find(event->enc_change.conn_handle,&d)) {
   ESP_LOGI(TAG,"SECURITY conn=%u status=%d encrypted=%u bonded=%u",d.conn_handle,event->enc_change.status,d.sec_state.encrypted,d.sec_state.bonded);
   if(d.sec_state.encrypted && d.sec_state.bonded) {
    /* The v0.2.2 table moves BAE8 by two handles. Let subscribed bonded
       clients invalidate their old GATT cache through the standard service. */
    ble_svc_gatt_changed(1,0xffff);
    ESP_LOGI(TAG,"GATT_SERVICE_CHANGED queued for subscribed clients");
   }
   struct link *l=find_link(d.conn_handle);if(l) {l->encrypted=d.sec_state.encrypted;l->auth_due_ms=now_ms()+100;memcpy(l->peer,d.peer_id_addr.val,6);l->peer_type=d.peer_id_addr.type;}
  }
  return 0;
 }
 case BLE_GAP_EVENT_REPEAT_PAIRING: {
  struct ble_gap_conn_desc d;
  ESP_LOGI(TAG,"REPEAT_PAIRING conn=%u",event->repeat_pairing.conn_handle);
  if(!ble_gap_conn_find(event->repeat_pairing.conn_handle,&d)) ble_store_util_delete_peer(&d.peer_id_addr);
  return BLE_GAP_REPEAT_PAIRING_RETRY;
 }
 case BLE_GAP_EVENT_MTU: ESP_LOGI(TAG,"MTU conn=%u value=%u",event->mtu.conn_handle,event->mtu.value);return 0;
 case BLE_GAP_EVENT_CONN_UPDATE: {
  struct ble_gap_conn_desc d;
  if(!ble_gap_conn_find(event->conn_update.conn_handle,&d))
   ESP_LOGI(TAG,"CONN_UPDATE conn=%u status=%d interval=%u latency=%u timeout=%u",d.conn_handle,event->conn_update.status,d.conn_itvl,d.conn_latency,d.supervision_timeout);
  return 0;
 }
 case BLE_GAP_EVENT_PHY_UPDATE_COMPLETE: ESP_LOGI(TAG,"PHY conn=%u status=%d tx=%u rx=%u",event->phy_updated.conn_handle,event->phy_updated.status,event->phy_updated.tx_phy,event->phy_updated.rx_phy);return 0;
 case BLE_GAP_EVENT_ADV_COMPLETE: advertise();return 0;
 default:return 0;
 }
}
static void touch_event(uint8_t type,uint8_t v0,uint8_t v1) {
 uint8_t p[11];uint32_t timestamp=(uint32_t)((esp_timer_get_time()*1024)/1000000);
 if(!r1_legacy_touch(type,v0,v1,timestamp,p,sizeof(p))) {ESP_LOGW(TAG,"INVALID_TOUCH_TYPE");return;}
 if(type!=8 && last_touch_tick && timestamp-last_touch_tick<100)
  ESP_LOGW(TAG,"TOUCH_WITHIN_100_TICKS G2 may suppress this event");
 last_touch_tick=timestamp;
 unsigned sent=0;
 for(unsigned i=0;i<3;i++) if(gesture_ready(&links[i]))
  sent+=queue_packet(&links[i],tx1_handle,p,sizeof(p));
 if(sent && (type==0 || type==9)) {
  if(sending_source==R1_SOURCE_G1) g1_hold_queued=true;
  if(sending_source==R1_SOURCE_TOUCH) touch_hold_queued=true;
 }
 if(type==8) g1_hold_queued=touch_hold_queued=false;
 ESP_LOGI(TAG,"TOUCH type=%u v0=%u v1=%u queued=%u source=%d selected=%d",type,v0,v1,sent,source_enabled,selected_conn);
}
static void gesture(char c) {
 switch(c) {
 case 's':touch_event(1,0,0);break;
 case 'd':touch_event(2,0,0);break;
 case 'h':touch_event(0,0,0);break;
 case 'm':touch_event(9,0,0);break; /* Newer R1 tap-then-long report. */
 case 'u':touch_event(4,1,1);break;
 case 'j':touch_event(5,1,1);break;
 case 'r':touch_event(8,0,0);break;
 default:break;
 }
}
#if R1_BUTTON_GPIO >= 0 || R1_NAV_BUTTON_GPIO >= 0 || R1_TOUCH_ENABLED
static void board_button_enqueue(char command,unsigned source,bool repeat) {
 /* No repeat backlog in either the input or BLE notification queue. */
 if(repeat) for(unsigned i=0;i<tx_count;i++) {
  const struct tx_packet *t=&tx_queue[(tx_head+i)%32];
  if(t->repeat && t->source==source) return;
 }
 if(!r1_input_queue_push(&button_pending,(struct r1_pending_input){command,source,repeat}))
  ESP_LOGW(TAG,"BUTTON_QUEUE_FULL");
}
#endif
static void cancel_physical_inputs(unsigned sources,bool repeats_only) {
#if R1_BUTTON_GPIO >= 0 || R1_NAV_BUTTON_GPIO >= 0 || R1_TOUCH_ENABLED
 r1_input_queue_cancel(&button_pending,sources,repeats_only);
#endif
 unsigned kept=0;
 for(unsigned i=0;i<tx_count;i++) {
  struct tx_packet *t=&tx_queue[(tx_head+i)%32];
  if(!(t->source&sources) || (repeats_only && !t->repeat))
   tx_queue[(tx_head+kept++)%32]=*t;
 }
 tx_count=kept;
}
static void reset_physical_inputs(void) {
 cancel_physical_inputs(R1_SOURCE_ALL,false);
 g1_hold_queued=touch_hold_queued=false;
#if R1_BUTTON_GPIO >= 0
 r1_button_init(&board_button,!gpio_get_level(R1_BUTTON_GPIO),(uint32_t)now_ms());
#endif
#if R1_NAV_BUTTON_GPIO >= 0
 r1_button_init(&nav_button,!gpio_get_level(R1_NAV_BUTTON_GPIO),(uint32_t)now_ms());
#endif
#if R1_TOUCH_ENABLED
 r1_touch_hw_reset();
 r1_touch_gesture_init(&touch_gesture,true,(uint32_t)now_ms());
#endif
}
static bool physical_repeat_ready(unsigned source,uint32_t current) {
 uint32_t previous=source==R1_SOURCE_NAV?last_nav_sent_ms:last_swipe_sent_ms;
 uint32_t interval=source==R1_SOURCE_NAV?R1_NAV_BUTTON_REPEAT_MS:R1_TOUCH_REPEAT_MS;
 return interval && (uint32_t)(current-previous)>=interval;
}
#if R1_TOUCH_ENABLED
static void cancel_touch_gesture(bool ready,uint32_t current) {
 cancel_physical_inputs(R1_SOURCE_TOUCH,false);
 /* Completion must survive further bad samples, standby or a manual pause. */
 if(ready && touch_hold_queued) gesture('r');
 touch_hold_queued=false;
 r1_touch_gesture_init(&touch_gesture,true,current);
}
#endif
#if R1_TOUCH_ENABLED && R1_BUTTON_GPIO >= 0 && R1_NAV_BUTTON_GPIO >= 0
static void toggle_touch(void) {
 touch_user_enabled=!touch_user_enabled;
 cancel_physical_inputs(R1_SOURCE_TOUCH,false);
 r1_touch_hw_set_active(touch_user_enabled && !user_idle.waiting);
 r1_touch_gesture_init(&touch_gesture,true,(uint32_t)now_ms());
 r1_haptic_touch_toggle(touch_user_enabled);
 /* Feedback acknowledges the toggle, independent of persistence success. */
 esp_err_t e=nvs_set_u8(settings,"touch_on",touch_user_enabled?1:0);
 if(e==ESP_OK) e=nvs_commit(settings);
 touch_preference_saved=e==ESP_OK;
 ESP_LOGI(TAG,"TOUCH_USER enabled=%d saved=%d",touch_user_enabled,touch_preference_saved);
 if(e!=ESP_OK) ESP_LOGE(TAG,"NVS_SAVE key=touch_on error=%s",esp_err_to_name(e));
}
#endif
static void board_buttons_update(bool ready,bool button_down,bool nav_down,uint32_t current) {
 (void)ready;(void)button_down;(void)nav_down;(void)current;
 /* An IRQ can arrive between the edge drain and a live GPIO sample. Never
    replay its older timestamp backwards into unsigned debounce arithmetic. */
 if((int32_t)(current-button_sample_ms)<0) current=button_sample_ms;
 button_sample_ms=current;
#if R1_TOUCH_ENABLED && R1_BUTTON_GPIO >= 0 && R1_NAV_BUTTON_GPIO >= 0
 unsigned chord=r1_chord_update(&touch_chord,button_down|(nav_down<<1),current,
   R1_BUTTON_DEBOUNCE_MS,R1_TOUCH_TOGGLE_WINDOW_MS,R1_TOUCH_TOGGLE_HOLD_MS);
 if(chord&R1_CHORD_START) {
  bool release=g1_hold_queued || touch_hold_queued;
  reset_physical_inputs();
  /* Finish an already-started long tap; the chord never sends a new gesture. */
  if(release && ready) gesture('r');
  ESP_LOGI(TAG,"TOUCH_CHORD start");
 }
 if(chord&R1_CHORD_TOGGLE) toggle_touch();
 if(chord&R1_CHORD_BLOCK) {
  r1_button_init(&board_button,button_down,current);
  r1_button_init(&nav_button,nav_down,current);
  return;
 }
#endif
#if R1_BUTTON_GPIO >= 0
 if(button_down!=board_button.raw) ESP_LOGI(TAG,"BUTTON_RAW down=%d ready=%d",button_down,ready);
 if(!ready) r1_button_init(&board_button,button_down,(uint32_t)current);
 bool button_was_stable=board_button.stable;
 unsigned events=r1_button_update(&board_button,button_down,(uint32_t)current,
   R1_BUTTON_DEBOUNCE_MS,R1_BUTTON_HOLD_MS,R1_BUTTON_DOUBLE_MS,R1_BUTTON_FOLLOWUP_HOLD_MS);
 if(board_button.stable!=button_was_stable)
  ESP_LOGI(TAG,"BUTTON_EDGE down=%d ready=%d followup=%d held=%d hold_ms=%"PRIu32" elapsed_ms=%"PRIu32,
    board_button.stable,ready,board_button.followup,board_button.held,board_button.active_hold_ms,
    (uint32_t)current-board_button.pressed_ms);
 if(events) ESP_LOGI(TAG,"BUTTON events=%u",events);
 if(events&R1_INPUT_CLICK) board_button_enqueue('s',R1_SOURCE_G1,false);
 if(events&R1_INPUT_DOUBLE) board_button_enqueue('d',R1_SOURCE_G1,false);
 if(events&R1_INPUT_TAP_HOLD) board_button_enqueue('m',R1_SOURCE_G1,false);
 if(events&R1_INPUT_HOLD) board_button_enqueue('h',R1_SOURCE_G1,false);
 if(events&R1_INPUT_RELEASE) board_button_enqueue('r',R1_SOURCE_G1,false);
#endif
#if R1_NAV_BUTTON_GPIO >= 0
 if(!nav_down) cancel_physical_inputs(R1_SOURCE_NAV,true);
 if(nav_down!=nav_button.raw) ESP_LOGI(TAG,"NAV_BUTTON_RAW down=%d ready=%d",nav_down,ready);
 if(!ready) r1_button_init(&nav_button,nav_down,(uint32_t)current);
 bool nav_was_stable=nav_button.stable;
 bool nav_was_held=nav_button.held;
 unsigned nav_action=r1_nav_button_update(&nav_button,nav_down,(uint32_t)current,
   R1_BUTTON_DEBOUNCE_MS,R1_NAV_BUTTON_HOLD_MS,R1_NAV_BUTTON_DOUBLE_MS,
   R1_NAV_BUTTON_FOLLOWUP_HOLD_MS,R1_NAV_BUTTON_REPEAT_MS);
 if(nav_button.stable!=nav_was_stable)
  ESP_LOGI(TAG,"NAV_BUTTON_EDGE down=%d ready=%d held=%d",nav_button.stable,ready,nav_button.held);
 if(nav_action) ESP_LOGI(TAG,"NAV_BUTTON action=%s repeat=%d",nav_action==R1_NAV_UP?"up":"down",nav_was_held);
 if(nav_action==R1_NAV_DOWN) board_button_enqueue('j',R1_SOURCE_NAV,nav_was_held);
 if(nav_action==R1_NAV_UP) board_button_enqueue('u',R1_SOURCE_NAV,nav_was_held);
#endif
}
static void idle_transition(bool before) {
 if(before==user_idle.waiting) return;
 __atomic_store_n(&waiting_snapshot,user_idle.waiting,__ATOMIC_RELEASE);
 r1_touch_hw_set_active(touch_user_enabled && !user_idle.waiting);
#if R1_TOUCH_ENABLED
 cancel_physical_inputs(R1_SOURCE_TOUCH,true);
 r1_touch_gesture_init(&touch_gesture,true,(uint32_t)now_ms());
#endif
 ESP_LOGI(TAG,"POWER_USER state=%s entries=%lu resumes=%lu",user_idle.waiting?"waiting":"active",
          (unsigned long)user_idle.entries,(unsigned long)user_idle.resumes);
}
static uint32_t idle_timeout(void) {
#if R1_BUTTON_GPIO >= 0 || R1_NAV_BUTTON_GPIO >= 0
 return R1_IDLE_TIMEOUT_MS;
#else
 return 0;
#endif
}
static void physical_button_activity(void) {
 bool before=user_idle.waiting;
 r1_idle_update(&user_idle,(uint32_t)now_ms(),idle_timeout(),true,false,true);
 idle_transition(before);
}
static void board_inputs_poll(int64_t current) {
 bool ready=false;
 for(unsigned i=0;i<3;i++) if(gesture_ready(&links[i])) ready=true;
 (void)ready;
#if R1_TOUCH_ENABLED
 bool touch_allowed=ready && touch_user_enabled && !user_idle.waiting;
#if R1_BUTTON_GPIO >= 0 && R1_NAV_BUTTON_GPIO >= 0
 touch_allowed=touch_allowed && !touch_chord.blocked;
#endif
 if(touch_allowed) {
 if(r1_touch_hw_overflow()) {
  cancel_touch_gesture(ready,(uint32_t)current);
  ESP_LOGW(TAG,"TOUCH_QUEUE_OVERFLOW gesture canceled");
 }
 struct r1_touch_sample sample;
 for(unsigned i=0;i<32 && r1_touch_hw_pop(&sample);i++) {
  if(!sample.valid || !ready || current-sample.ms>R1_TOUCH_STALE_MS) {
   cancel_touch_gesture(ready,(uint32_t)current);continue;
  }
  bool was_down=touch_gesture.contact;
  unsigned tp=r1_touch_gesture_update(&touch_gesture,sample.down,sample.position?sample.x:-1,sample.position?sample.y:-1,
   (uint32_t)sample.ms,R1_BUTTON_HOLD_MS,R1_BUTTON_DOUBLE_MS,R1_BUTTON_FOLLOWUP_HOLD_MS,
   R1_TOUCH_TAP_SLOP_PX,R1_TOUCH_SWIPE_PX,R1_TOUCH_REPEAT_MS);
  if(was_down!=sample.down) ESP_LOGI(TAG,"TOUCH_EDGE down=%d x=%u y=%u",sample.down,sample.x,sample.y);
  if(tp) ESP_LOGI(TAG,"TOUCH_GESTURE events=%u x=%u y=%u",tp,sample.x,sample.y);
  if(!sample.down) cancel_physical_inputs(R1_SOURCE_TOUCH,true);
  if(tp&R1_INPUT_CLICK) board_button_enqueue('s',R1_SOURCE_TOUCH,false);
  if(tp&R1_INPUT_DOUBLE) board_button_enqueue('d',R1_SOURCE_TOUCH,false);
  if(tp&R1_INPUT_TAP_HOLD) board_button_enqueue('m',R1_SOURCE_TOUCH,false);
  if(tp&R1_INPUT_HOLD) board_button_enqueue('h',R1_SOURCE_TOUCH,false);
  if(tp&R1_INPUT_RELEASE) board_button_enqueue('r',R1_SOURCE_TOUCH,false);
  if(tp&R1_INPUT_UP) board_button_enqueue(R1_TOUCH_SWIPE_REVERSE?'j':'u',R1_SOURCE_TOUCH,(tp&R1_INPUT_REPEAT)!=0);
  if(tp&R1_INPUT_DOWN) board_button_enqueue(R1_TOUCH_SWIPE_REVERSE?'u':'j',R1_SOURCE_TOUCH,(tp&R1_INPUT_REPEAT)!=0);
 }
 struct r1_touch_sample last_sample=r1_touch_hw_get();
 if(!last_sample.down) cancel_physical_inputs(R1_SOURCE_TOUCH,true);
 if(!ready || !last_sample.valid || current-last_sample.ms>R1_TOUCH_STALE_MS) {
  cancel_touch_gesture(ready,(uint32_t)current);
 }
 } else {
  cancel_touch_gesture(ready,(uint32_t)current);
 }
#endif
 /* Replay captured edges on the host, settling the prior level first.
    Do not reinitialize armed buttons when leaving user standby. */
 struct button_edge edge;
 if(__atomic_exchange_n(&button_edge_overflow,0,__ATOMIC_RELAXED)) {
  xQueueReset(button_edges);
  reset_physical_inputs();
#if R1_TOUCH_ENABLED && R1_BUTTON_GPIO >= 0 && R1_NAV_BUTTON_GPIO >= 0
  r1_chord_init(&touch_chord,3,(uint32_t)current);
#endif
#if R1_BUTTON_GPIO >= 0
  r1_button_init(&board_button,!gpio_get_level(R1_BUTTON_GPIO),(uint32_t)current);
#endif
#if R1_NAV_BUTTON_GPIO >= 0
  r1_button_init(&nav_button,!gpio_get_level(R1_NAV_BUTTON_GPIO),(uint32_t)current);
#endif
  ESP_LOGW(TAG,"BUTTON_EDGE_OVERFLOW; release buttons before retrying");
 }
 while(xQueueReceive(button_edges,&edge,0)==pdTRUE) {
  bool button_down=false,nav_down=false;
#if R1_BUTTON_GPIO >= 0
  button_down=board_button.raw;
#endif
#if R1_NAV_BUTTON_GPIO >= 0
  nav_down=nav_button.raw;
#endif
  if(edge.down) physical_button_activity();
  board_buttons_update(ready,button_down,nav_down,edge.ms);
  if(edge.pin==R1_BUTTON_GPIO) button_down=edge.down;
  if(edge.pin==R1_NAV_BUTTON_GPIO) nav_down=edge.down;
  board_buttons_update(ready,button_down,nav_down,edge.ms);
 }
 bool button_down=false,nav_down=false;
 current=now_ms();
#if R1_BUTTON_GPIO >= 0
 button_down=!gpio_get_level(R1_BUTTON_GPIO);
#endif
#if R1_NAV_BUTTON_GPIO >= 0
 nav_down=!gpio_get_level(R1_NAV_BUTTON_GPIO);
#endif
 if(button_down || nav_down) physical_button_activity();
 board_buttons_update(ready,button_down,nav_down,(uint32_t)current);
#if R1_BUTTON_GPIO >= 0
 rearm_button(R1_BUTTON_GPIO,button_down);
#endif
#if R1_NAV_BUTTON_GPIO >= 0
 rearm_button(R1_NAV_BUTTON_GPIO,nav_down);
#endif
#if R1_BUTTON_GPIO >= 0 || R1_NAV_BUTTON_GPIO >= 0 || R1_TOUCH_ENABLED
 if(!ready) cancel_physical_inputs(R1_SOURCE_ALL,false);
 uint32_t button_tick=(uint32_t)((esp_timer_get_time()*1024)/1000000);
 bool repeat_ready=true;
 const struct r1_pending_input *input=r1_input_queue_peek(&button_pending);
 if(input && input->repeat) repeat_ready=physical_repeat_ready(input->source,(uint32_t)current);
 if(input && repeat_ready && (input->command=='r' || !last_touch_tick || button_tick-last_touch_tick>=R1_BUTTON_INTERVAL_TICKS)) {
  sending_source=input->source;sending_repeat=input->repeat;
  gesture(input->command);
  sending_source=0;sending_repeat=false;
  if((input->command=='u' || input->command=='j') && input->source==R1_SOURCE_NAV) {
#if R1_NAV_BUTTON_GPIO >= 0
   nav_button.nav_repeat_ms=(uint32_t)current;
#endif
  }
  r1_input_queue_pop(&button_pending);
 }
#else
 (void)current;
#endif
#if R1_ENCODER_A_GPIO >= 0 && R1_ENCODER_B_GPIO >= 0
 if(__atomic_exchange_n(&encoder_overflow,0,__ATOMIC_RELAXED)) {
  xQueueReset(encoder_queue);r1_encoder_init(&board_encoder,encoder_phase());pending_encoder=0;
  ESP_LOGW(TAG,"ENCODER_OVERFLOW resynchronized (steps dropped)");
 }
 uint8_t phase;
 for(unsigned i=0;i<128 && xQueueReceive(encoder_queue,&phase,0)==pdTRUE;i++) {
  int delta=r1_encoder_update(&board_encoder,phase,R1_ENCODER_EDGES_PER_STEP);
  if(!delta) continue;
  if(R1_ENCODER_REVERSE) delta=-delta;
  pending_encoder+=delta;
  if(pending_encoder>R1_ENCODER_PENDING_MAX) pending_encoder=R1_ENCODER_PENDING_MAX;
  if(pending_encoder<-R1_ENCODER_PENDING_MAX) pending_encoder=-R1_ENCODER_PENDING_MAX;
  ESP_LOGI(TAG,"ENCODER delta=%d pending=%d",delta,pending_encoder);
 }
 if(!ready) {pending_encoder=0;return;} /* Never replay pre-connection rotation. */
 uint32_t tick=(uint32_t)((esp_timer_get_time()*1024)/1000000);
 if(pending_encoder && (!last_touch_tick || tick-last_touch_tick>=R1_ENCODER_INTERVAL_TICKS)) {
  if(pending_encoder>0) {pending_encoder--;gesture('u');}
  else {pending_encoder++;gesture('j');}
 }
#endif
}
static void dump_status(void) {
 ESP_LOGI(TAG,"POWER state=%s uptime_ms=%lld idle_age_ms=%lu entries=%lu resumes=%lu disconnects=%lu g2_disconnects=%lu host_resets=%lu",
          user_idle.waiting?"waiting":"active",(long long)now_ms(),
          (unsigned long)((uint32_t)now_ms()-user_idle.last_activity_ms),(unsigned long)user_idle.entries,
          (unsigned long)user_idle.resumes,(unsigned long)disconnect_count,
          (unsigned long)glasses_disconnect_count,(unsigned long)host_reset_count);
 ESP_LOGI(TAG,"STATUS firmware=%s adv=%d tx_pending=%u source=%d selected=%d",R1_FIRMWARE_VERSION,ble_gap_adv_active(),tx_count,source_enabled,selected_conn);
 struct r1_battery b=r1_battery_get();
 ESP_LOGI(TAG,"BATTERY valid=%d percent=%u filtered_mv=%u age_ms=%lld",b.valid,b.percent,b.millivolts,(long long)(b.valid?now_ms()-b.sample_ms:-1));
 struct r1_usb_power vin=r1_usb_power_get();
 ESP_LOGI(TAG,"USB_VIN valid=%d mv=%u present=%d lock=%d release_pending=%d age_ms=%lld failures=%lu",
          vin.valid,vin.millivolts,vin.present,vin.lock_held,vin.release_pending,
          (long long)(vin.sample_ms?now_ms()-vin.sample_ms:-1),(unsigned long)vin.failures);
 struct r1_touch_sample tp=r1_touch_hw_get();
 ESP_LOGI(TAG,"TOUCH_PANEL enabled=%d user_enabled=%d saved=%d valid=%d down=%d x=%u y=%u age_ms=%lld",R1_TOUCH_ENABLED,touch_user_enabled,touch_preference_saved,tp.valid,tp.down,tp.x,tp.y,(long long)(tp.ms?now_ms()-tp.ms:-1));
 log_bytes("TARGETS_LE_RAW",0,targets,sizeof(targets));
 for(unsigned i=0;i<3;i++) if(links[i].used) {
  struct link *l=&links[i];
  ESP_LOGI(TAG,"LINK conn=%u role=%s ch1=%d ch2=%d encrypted=%d mtu=%u touch=%d state=%02x target=%d",
   l->handle,l->phone?"phone":l->glasses?"glasses":"unknown",l->ch1.subscribed,l->notify2,l->encrypted,ble_att_mtu(l->handle),l->touch_enabled,l->glasses_status,r1_target_match(targets,l->peer));
  if(l->glasses) log_route(l);
 }
}
static void console_dispatch(const char *text) {
 unsigned type,v0,v1;char trailing;
#if R1_G2_DIAG
 if(!strcmp(text,"diag")) {diag_status();return;}
 if(!strcmp(text,"diag on") || !strcmp(text,"diag off")) {
  bool enabled=!strcmp(text,"diag on");
  if(enabled!=compat_enabled) {
   compat_enabled=enabled;
   for(unsigned i=0;i<3;i++) {
    struct link *l=&links[i];
    if(!l->used || !l->glasses || l->ch1.subscribed || !r1_ch1_setup_seen(&l->ch1)) continue;
    /* Drop queued compatibility packets even if the operator immediately switches back on. */
    l->generation=++next_generation;
    reset_physical_inputs();
    if(ch1_route(l)==R1_CH1_COMPAT) glasses_state(l);
   }
  }
  diag_status();return;
 }
#endif
 if(strlen(text)==1 && strchr("sdhmujr",text[0])) {gesture(text[0]);return;}
 if(!strcmp(text,"menu")) {gesture('m');return;}
 if(!strcmp(text,"status")) {dump_status();return;}
 if(!strcmp(text,"pm")) {dump_status();esp_pm_dump_locks(stdout);return;}
 if(!strcmp(text,"auto")) {selected_conn=-1;ESP_LOGI(TAG,"SELECT auto");return;}
 if(sscanf(text,"select %u %c",&type,&trailing)==1 && type<=UINT16_MAX) {
  struct link *l=find_link((uint16_t)type);
  if(!l || !l->glasses) {ESP_LOGW(TAG,"SELECT_REQUIRES_GLASSES_LINK");return;}
  selected_conn=(int)type;ESP_LOGI(TAG,"SELECT conn=%u",type);return;
 }
 if(sscanf(text,"event %u %u %u %c",&type,&v0,&v1,&trailing)==3 && type<=255 && v0<=255 && v1<=255) {
  touch_event(type,v0,v1);return;
 }
 /* Explicit diagnostic notification; bypasses gesture gates, never runs
    automatically and never changes persistent bonds/targets. */
 if(!strncmp(text,"send ",5)) {
  char *end;const char *p=text+5;
  unsigned long conn=strtoul(p,&end,10);if(end==p || !isspace((unsigned char)*end) || conn>UINT16_MAX) goto invalid;
  p=end;unsigned long channel=strtoul(p,&end,10);if(end==p || !isspace((unsigned char)*end) || (channel!=1 && channel!=2)) goto invalid;
  struct link *l=find_link((uint16_t)conn);
  if(!l || (channel==1?!l->ch1.subscribed:!l->notify2)) {ESP_LOGW(TAG,"SEND_REQUIRES_SUBSCRIPTION");return;}
  p=end;uint8_t bytes[244];size_t n=0;
  while(*p) {
   while(isspace((unsigned char)*p)) p++;
   if(!*p) break;
   if(!isxdigit((unsigned char)p[0]) || !isxdigit((unsigned char)p[1]) || n==sizeof(bytes)) goto invalid;
   char hex[3]={p[0],p[1],0};bytes[n++]=(uint8_t)strtoul(hex,NULL,16);p+=2;
  }
  if(!n) goto invalid;
  ESP_LOGI(TAG,"MANUAL_SEND conn=%lu channel=%lu len=%u",conn,channel,(unsigned)n);
  queue_packet(l,channel==1?tx1_handle:tx2_handle,bytes,n);return;
 }
 if(!strcmp(text,"help") || !strcmp(text,"?")) {
#if R1_G2_DIAG
  ESP_LOGI(TAG,"G2 diagnostic: diag | diag on | diag off");
#endif
  ESP_LOGI(TAG,"Commands: status | pm (power locks) | s d h m u j r | menu (type9) | event TYPE V0 V1 | select CONN | auto | send CONN CHANNEL HEX");return;
 }
invalid:
 ESP_LOGW(TAG,"INVALID_COMMAND (help for syntax)");
}
static void tick(struct ble_npl_event *ev) {
 (void)ev;struct console_command command;
 /* One command per tick so manual bursts do not starve the BLE host. */
 if(xQueueReceive(input_queue,&command,0)==pdTRUE) console_dispatch(command.text);
 int64_t current=now_ms();
 /* The measurement task publishes a snapshot only. BLE stays on this host. */
 static bool battery_sent;
 static uint8_t battery_percent_sent;
 static int64_t battery_sent_ms;
 struct r1_battery b=r1_battery_get();
 if(b.valid && tx_count<=24 && (!battery_sent || b.percent!=battery_percent_sent || current-battery_sent_ms>=R1_BATTERY_NOTIFY_MS)) {
  for(unsigned i=0;i<3;i++) if(links[i].used) {
   if(links[i].glasses && ch1_route(&links[i])!=R1_CH1_BLOCKED) glasses_battery(&links[i]);
   if(links[i].phone && links[i].encrypted && links[i].notify2 && !links[i].phone_auth_pending) status_notify(&links[i]);
  }
  battery_sent=true;battery_percent_sent=b.percent;battery_sent_ms=current;
 }
 for(unsigned i=0;i<3;i++) if(links[i].used) {
  struct link *l=&links[i];
  if(l->rx.active && current-l->last_rx_ms>R1_REASSEMBLY_TIMEOUT_MS) {memset(&l->rx,0,sizeof(l->rx));ESP_LOGW(TAG,"RX_TIMEOUT conn=%u",l->handle);}
  if(l->initial_state_pending && ch1_route(l)!=R1_CH1_BLOCKED) glasses_state(l);
  if(l->phone_auth_pending && l->encrypted && l->notify2 && current>=l->auth_due_ms && tx_count<=30) {
   struct r1_model m={.module=1,.serial=notification_serial++,.command=0,.subcommand=8};
   const uint8_t ok=0;reply(l,&m,2,&ok,1);status_notify(l);l->phone_auth_pending=false;
   ESP_LOGI(TAG,"PHONE_AUTH_NOTIFY conn=%u",l->handle);
  }
 }
 board_inputs_poll(current);
 current=now_ms();
 if(tx_count) {
  struct tx_packet *t=&tx_queue[tx_head];struct link *l=find_link(t->conn);bool remove=false;
  if(!l || l->generation!=t->generation ||
     (t->attr==tx1_handle?ch1_route(l)==R1_CH1_BLOCKED:!l->notify2)) remove=true;
  else if(current-t->queued_ms>R1_TX_TIMEOUT_MS) {ESP_LOGW(TAG,"TX_TIMEOUT conn=%u len=%u mtu=%u",t->conn,t->len,ble_att_mtu(t->conn));remove=true;}
  else if(t->repeat && !physical_repeat_ready(t->source,(uint32_t)current)) { /* Keep repeat spacing at BLE handoff too. */ }
  else if(t->len>ble_att_mtu(t->conn)-3) { /* wait for MTU exchange until the deadline */ }
  else {
   struct os_mbuf *om=ble_hs_mbuf_from_flat(t->bytes,t->len);
   int rc=om?ble_gatts_notify_custom(t->conn,t->attr,om):BLE_HS_ENOMEM;
   if(t->attr==tx1_handle && (R1_G2_DIAG || !r1_power_waiting() || rc || t->len==11))
    ESP_LOGI(TAG,"G2_TX conn=%u ch1=%d route=%s opcode=%02x len=%u attempt=%u rc=%d",
             t->conn,l->ch1.subscribed,route_name(ch1_route(l)),t->len>=3?t->bytes[2]:0,
             t->len,(unsigned)t->retries+1,rc);
   if(!rc) {
    if(t->source && t->len==11 && (t->bytes[4]==4 || t->bytes[4]==5)) {
     if(t->source==R1_SOURCE_NAV) last_nav_sent_ms=(uint32_t)current;
     else if(t->source==R1_SOURCE_TOUCH) last_swipe_sent_ms=(uint32_t)current;
    }
    if(!r1_power_waiting()) log_bytes(t->attr==tx1_handle?"TX_CH1":"TX_CH2",t->conn,t->bytes,t->len);
    remove=true;
   }
   else if(++t->retries>=10) {ESP_LOGW(TAG,"TX_FAILED conn=%u rc=%d",t->conn,rc);remove=true;}
  }
  if(remove) {tx_head=(tx_head+1)%32;tx_count--;}
 }
 bool busy=tx_count || uxQueueMessagesWaiting(input_queue) || uxQueueMessagesWaiting(button_edges);
 bool touch_down=false,button_down=false;
#if R1_BUTTON_GPIO >= 0
 button_down|=board_button.raw || board_button.stable;
 busy|=board_button.pending_click;
#endif
#if R1_NAV_BUTTON_GPIO >= 0
 button_down|=nav_button.raw || nav_button.stable;
#endif
#if R1_BUTTON_GPIO >= 0 || R1_NAV_BUTTON_GPIO >= 0 || R1_TOUCH_ENABLED
 busy|=button_pending.count!=0;
#endif
#if R1_ENCODER_A_GPIO >= 0 && R1_ENCODER_B_GPIO >= 0
 busy|=pending_encoder || uxQueueMessagesWaiting(encoder_queue);
#endif
#if R1_TOUCH_ENABLED
 struct r1_touch_sample tp=r1_touch_hw_get();
 touch_down=tp.valid && tp.down;
 busy|=tp.valid && (touch_gesture.button.pending_click || touch_gesture.contact);
#endif
 bool before=user_idle.waiting;
 /* While down, use a high-level IRQ for release, keeping auto sleep off.
    Once released/debounced, both buttons return to low-level wake. */
 if(button_down!=button_awake_locked) {
  if(button_down) ESP_ERROR_CHECK(esp_pm_lock_acquire(button_awake_lock));
  else ESP_ERROR_CHECK(esp_pm_lock_release(button_awake_lock));
  button_awake_locked=button_down;
 }
 r1_idle_update(&user_idle,(uint32_t)current,idle_timeout(),button_down,touch_down,busy);
 idle_transition(before);
 uint32_t period=user_idle.waiting?R1_IDLE_HOST_POLL_MS:20;
 if(tx_count || uxQueueMessagesWaiting(input_queue)) period=20;
 for(unsigned i=0;i<3;i++) if(links[i].used &&
     (links[i].rx.active || links[i].phone_auth_pending ||
      (links[i].initial_state_pending && ch1_route(&links[i])!=R1_CH1_BLOCKED))) period=20;
 ble_npl_callout_reset(&ticker,ble_npl_time_ms_to_ticks32(period));
}
static void on_sync(void) {
 uint16_t cccd1=0,cccd2=0;
 int c1=ble_gatts_find_dsc(&service_uuid.u,&tx1_uuid.u,BLE_UUID16_DECLARE(0x2902),&cccd1);
 int c2=ble_gatts_find_dsc(&service_uuid.u,&tx2_uuid.u,BLE_UUID16_DECLARE(0x2902),&cccd2);
 ESP_LOGI(TAG,"GATT_LAYOUT rx1=%04x tx1=%04x cccd1=%04x rx2=%04x tx2=%04x cccd2=%04x",rx1_handle,tx1_handle,cccd1,rx2_handle,tx2_handle,cccd2);
 if(c1 || c2 || rx1_handle!=0x10 || tx1_handle!=0x12 || cccd1!=0x13 || rx2_handle!=0x15 || tx2_handle!=0x17 || cccd2!=0x18) {
  ESP_LOGE(TAG,"GATT_LAYOUT_MISMATCH; advertising disabled. Check SDK standard services and GAP PPCP settings.");
  return;
 }
 int rc=ble_hs_util_ensure_addr(0);assert(!rc);
 rc=ble_hs_id_infer_auto(0,&own_addr_type);assert(!rc);
 /* Use the ESP32-S3's public identity consistently for name/manufacturer. */
 rc=ble_hs_id_copy_addr(own_addr_type,identity_addr,NULL);assert(!rc);
 snprintf(device_name,sizeof(device_name),"EVEN R1_%02X%02X%02X",identity_addr[3],identity_addr[2],identity_addr[1]);
 ble_svc_gap_device_name_set(device_name);ble_svc_gap_device_appearance_set(0x0240);
 ESP_LOGI(TAG,"IDENTITY name=%s app=%s serial=%s",device_name,R1_APP_VERSION,R1_SERIAL);
 log_bytes("IDENTITY_ADDR_LE",0,identity_addr,6);
 size_t n=sizeof(targets);if(nvs_get_blob(settings,"targets",targets,&n)==ESP_OK && n==sizeof(targets)) log_bytes("SAVED_ADVSTART_PEERS",0,targets,n);
 else memset(targets,0,sizeof(targets));
 advertise();ble_npl_callout_reset(&ticker,ble_npl_time_ms_to_ticks32(20));
}
static void on_reset(int reason) {host_reset_count++;ESP_LOGE(TAG,"HOST_RESET reason=%d",reason);reset_physical_inputs();memset(links,0,sizeof(links));tx_count=0;tx_head=0;selected_conn=-1;}
static void host_task(void *p) {(void)p;nimble_port_run();nimble_port_freertos_deinit();}
void app_main(void) {
 r1_idle_init(&user_idle,(uint32_t)now_ms());
 ESP_ERROR_CHECK(esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP,0,"r1_button",&button_awake_lock));
 usb_serial_jtag_driver_config_t usb={.tx_buffer_size=1024,.rx_buffer_size=1024};
 ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&usb));
 board_inputs_init();
 esp_pm_config_t pm={.max_freq_mhz=R1_PM_MAX_CPU_MHZ,.min_freq_mhz=R1_PM_MIN_CPU_MHZ,.light_sleep_enable=true};
 ESP_ERROR_CHECK(esp_pm_configure(&pm));
 ESP_LOGI(TAG,"USB_POWER_CONFIG poll_ms=%u on_mv=%u off_mv=%u release_ms=%u",
          R1_USB_VIN_POLL_MS,R1_USB_VIN_ON_MV,R1_USB_VIN_OFF_MV,R1_USB_VIN_RELEASE_MS);
 ESP_LOGI(TAG,"POWER_CONFIG dfs=%d..%dMHz auto_light_sleep=1 main_xtal=40MHz idle_ms=%u",
          R1_PM_MIN_CPU_MHZ,R1_PM_MAX_CPU_MHZ,R1_IDLE_TIMEOUT_MS);
 r1_i2c_init();
 r1_haptic_init();
 r1_battery_init();
 /* Never auto-erase NVS on failure: persisted bonds must not silently vanish. */
 ESP_ERROR_CHECK(nvs_flash_init());ESP_ERROR_CHECK(nvs_open("r1test",NVS_READWRITE,&settings));
 uint8_t touch_on=1;
 esp_err_t preference_error=nvs_get_u8(settings,"touch_on",&touch_on);
 if(preference_error==ESP_OK && touch_on<=1) touch_user_enabled=touch_on!=0;
 else if(preference_error!=ESP_ERR_NVS_NOT_FOUND) {
  touch_preference_saved=false;
  ESP_LOGW(TAG,"NVS_LOAD key=touch_on error=%s value=%u",esp_err_to_name(preference_error),touch_on);
 }
 ESP_LOGI(TAG,"TOUCH_USER enabled=%d saved=%d",touch_user_enabled,touch_preference_saved);
 r1_touch_hw_set_active(touch_user_enabled);
#if R1_TOUCH_ENABLED
 r1_touch_gesture_init(&touch_gesture,true,(uint32_t)now_ms());
#endif
 r1_touch_hw_init();
 _Static_assert(sizeof(R1_SERIAL)==16,"R1_SERIAL must be 15 ASCII bytes");
 _Static_assert(sizeof(R1_APP_VERSION)<=16,"app version exceeds slot");
 _Static_assert(sizeof(R1_HW_VERSION)<=16,"hardware version exceeds slot");
 input_queue=xQueueCreate(8,sizeof(struct console_command));assert(input_queue);
 ESP_ERROR_CHECK(nimble_port_init());
 ble_hs_cfg.sync_cb=on_sync;ble_hs_cfg.reset_cb=on_reset;ble_hs_cfg.gatts_register_cb=gatt_register;
 ble_hs_cfg.sm_bonding=1;ble_hs_cfg.sm_mitm=0;ble_hs_cfg.sm_sc=0;ble_hs_cfg.sm_io_cap=BLE_HS_IO_NO_INPUT_OUTPUT;
 ble_hs_cfg.sm_our_key_dist=BLE_SM_PAIR_KEY_DIST_ENC|BLE_SM_PAIR_KEY_DIST_ID;
 ble_hs_cfg.sm_their_key_dist=BLE_SM_PAIR_KEY_DIST_ENC|BLE_SM_PAIR_KEY_DIST_ID;
 ble_hs_cfg.store_status_cb=ble_store_util_status_rr;
 ble_svc_gap_init();ble_svc_gatt_init();ble_store_config_init();
 assert(!ble_att_set_preferred_mtu(247));
 assert(!ble_gatts_count_cfg(services));assert(!ble_gatts_add_svcs(services));
 ble_npl_event_init(&host_work,tick,NULL);
 __atomic_store_n(&host_work_ready,true,__ATOMIC_RELEASE);
 ble_npl_callout_init(&ticker,nimble_port_get_dflt_eventq(),tick,NULL);
 nimble_port_freertos_init(host_task);
 ESP_LOGI(TAG,"Unofficial R1 compatible remote; StopWatch gestures tested with G2 2.3.2.14");
 ESP_LOGI(TAG,"FIRMWARE_VERSION=%s; type help then Enter",R1_FIRMWARE_VERSION);
#if R1_G2_DIAG
 ESP_LOGW(TAG,"G2_DIAG enabled=1; G2 compatibility after matching 0x88 or 0x85; diag off to stop");
#endif
 struct console_command command={0};size_t used=0;bool overflow=false;
 while(1) {
  uint8_t byte;
  if(usb_serial_jtag_read_bytes(&byte,1,portMAX_DELAY)!=1) continue;
  int c=byte;
  if(c=='\r' || c=='\n') {
   if(overflow) ESP_LOGW(TAG,"CONSOLE_LINE_TOO_LONG");
   else if(used) {command.text[used]=0;if(xQueueSend(input_queue,&command,0)!=pdTRUE) ESP_LOGW(TAG,"CONSOLE_QUEUE_FULL");else request_host_work();}
   used=0;overflow=false;
  } else if(c==8 || c==127) {if(used && !overflow) used--;}
  else if(!overflow) {if(used<sizeof(command.text)-1) command.text[used++]=(char)c;else overflow=true;}
 }
}
