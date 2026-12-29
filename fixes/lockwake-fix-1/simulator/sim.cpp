#include "kstub.h"
#include <ucontext.h>
#include <deque>
#include <functional>
static uint64_t gNow=1000000000ull; static bool gVerbose=true;
struct Co{ucontext_t c;std::vector<char>st;uint64_t due=0;void*ev=nullptr;bool done=false;bool woke=false;std::function<void()>fn;IOLock*waitLock=nullptr;int id;};
static std::vector<Co*>cos;static ucontext_t mainc;static Co*cur;static std::vector<TCall*>calls;
static void tramp(){cur->fn();cur->done=true;swapcontext(&cur->c,&mainc);}
static Co*spawn(std::function<void()>f){auto*c=new Co;c->id=(int)cos.size();c->fn=f;c->st.resize(262144);getcontext(&c->c);c->c.uc_stack.ss_sp=c->st.data();c->c.uc_stack.ss_size=c->st.size();c->c.uc_link=nullptr;makecontext(&c->c,tramp,0);c->due=gNow;cos.push_back(c);return c;}
static void yieldTill(uint64_t t){cur->due=t;swapcontext(&cur->c,&mainc);}
uint64_t mach_absolute_time(){return gNow;} void IOSleep(unsigned ms){yieldTill(gNow+ms*1000000ull);}
IOLock*IOLockAlloc(){return new IOLock;} void IOLockLock(IOLock*l){int me=cur?cur->id:-2;while(l->owner!=-1)yieldTill(gNow+100000);l->owner=me;} void IOLockUnlock(IOLock*l){l->owner=-1;}
thread_call_t thread_call_allocate(thread_call_func_t f,void*p){auto*t=new TCall{f,p,nullptr,0,false};calls.push_back(t);return t;}
bool thread_call_enter_delayed_with_leeway(thread_call_t t,void*p1,uint64_t d,uint64_t,uint32_t){bool w=t->pend;t->p1=p1;t->due=d;t->pend=true;return w;}
bool thread_call_enter_delayed(thread_call_t t,uint64_t d){return thread_call_enter_delayed_with_leeway(t,nullptr,d,0,0);} bool thread_call_enter(thread_call_t t){return thread_call_enter_delayed(t,gNow);} bool thread_call_cancel(thread_call_t t){bool w=t->pend;t->pend=false;return w;}
int kernel_thread_start(void(*f)(void*,int),void*a,thread_t*){spawn([=]{f(a,0);});return 0;}
static void*wEv;static uint64_t wDue;static bool wClr; int assert_wait_deadline(event_t e,int,uint64_t d){cur->ev=e;cur->woke=false;wDue=d;cur->due=d;return 0;} void clear_wait(thread_t,int){cur->ev=nullptr;cur->due=gNow;} int thread_block(void*){uint64_t d=cur->due;yieldTill(d);cur->ev=nullptr;return 0;}
void thread_wakeup(event_t e){for(auto*c:cos)if(c->ev==e){c->ev=nullptr;c->due=gNow;}}
static std::map<std::string,unsigned>args={{"backlight",1},{"buttons",1},{"opd-dynvol",1}};
bool PE_parse_boot_argn(const char*k,void*p,int n){auto i=args.find(k);if(i==args.end())return false;memcpy(p,&i->second,n<4?n:4);return true;}
void IOLog(const char*,...){}
static uint64_t t0;static double T(){return(gNow-t0)/1e9;}
static void say(const char*f,...){if(!gVerbose)return;va_list a;va_start(a,f);printf("   %7.3fs  ",T());vprintf(f,a);va_end(a);puts("");}
extern "C" { void sm8845_usbcon_printf(const char*f,...){if(!gVerbose)return;char b[400];va_list a;va_start(a,f);vsnprintf(b,400,f,a);va_end(a);for(char*p=b;*p;++p)if(*p=='\r'||*p=='\n')*p=0;printf("   %7.3fs  drv: %s\n",T(),b);}
volatile uint32_t opd2515_touch_seq,opd2515_touch_count,opd2515_touch_cancel_mask,opd2515_touch_max_x,opd2515_touch_max_y;volatile int32_t opd2515_touch_x[10],opd2515_touch_y[10],opd2515_touch_id[10];volatile uint32_t native_touch_edge_stats[4],native_touch_hid_multi[3];
void opd2515_touch_set_sink(void(*)(void*),void*){} void opd2515_touch_set_sleep(int){} void opd2515_touch_probe(){} void native_hid_input_probe(){}
bool opd2515_dpu_panel_transition(bool in,uint64_t){IOSleep(in?20:110);return true;} void opd2515_sensors_set_sleep(int){} void opd2515_penchg_set_screen_on(int){} void opd2515_flash_set_screen_off(int){} void opd2515_camera_set_screen_off(int){} void opd2515_dp_set_screen_off(int){} void opd2515_audio_sleep_async(int){} int opd2515_gpu_park(int,uint32_t){return 0;} void opd2515_battery_wake_if_slow(){} int opd2515_sleep_screen_later(){return 0;} int opd2515_lpm_is_sleeping(){return 0;} void opd2515_pmic_irq_init(uint32_t,void(*)(void)){} int opd2515_pmic_keys_armed(){return 1;}
int opd2515_sensors_get_telemetry(int32_t*,int8_t*,uint8_t*,int32_t*,uint8_t*,uint8_t*){return 0;} void sm8845_usbcon_register_cmd(int(*)(const char*)){}
static int blPct=55; void opd2515_dpu_set_backlight(int p){blPct=p;} void opd2515_dpu_set_backlight_raw_dbv(uint32_t){} void opd2515_dpu_set_restore_backlight_pct(int){} int opd2515_dpu_get_backlight_pct(){return blPct;} kern_return_t OSKextLoadKextWithIdentifier(const char*){return 0;}
void opd2515_backlight27_probe(); void opd2515_input_bridge_start(); void native_buttons_set_sink(int(*)(void*,uint32_t),void*); int opd2515_buttons_is_screen_off(); void opd2515_buttons_wake_by_touch(); }
uint32_t sim_rd(uint64_t){return 0;} static bool keyDown; bool sim_key(uint32_t apid,uint8_t&o){o=apid==1?(keyDown?0x80:0):1;return true;}
IOReturn sim_cb(OSDictionary*);
// SpringBoard model: wakes on Power down, locks on a short Power up, long hold keeps the screen lit.
static bool sbAwake=true;static uint32_t lastMask;static uint64_t downAt;static bool downWoke;static int sbGen;static unsigned lockMs=150,wakeMs=120;static bool staleZero=false;
static void cb(int pct){auto*d=OSDictionary::withCapacity(1);d->setObject("brightness",OSNumber::withNumber(pct?(uint64_t)pct*65536/100:0,32));sim_cb(d);}
static void sbSet(bool on){sbAwake=on;int g=++sbGen;say("SpringBoard -> %s",on?"AWAKE (draws)":"LOCKED (black frames)");spawn([=]{if(on&&staleZero){IOSleep(40);cb(0);}IOSleep(on?wakeMs:lockMs);if(g==sbGen)cb(on?55:0);});}
static int sink(void*,uint32_t m){bool d=m&2,w=lastMask&2;lastMask=m;if(d&&!w){downAt=gNow;downWoke=!sbAwake;if(!sbAwake)sbSet(true);}else if(!d&&w){if(!downWoke&&gNow-downAt<600000000ull)sbSet(false);}return 0;}
static void run(uint64_t until){for(;;){uint64_t best=~0ull;Co*bc=nullptr;TCall*bt=nullptr;for(auto*c:cos)if(!c->done&&c->due<best){best=c->due;bc=c;}for(auto*t:calls)if(t->pend&&t->due<best){best=t->due;bt=t;bc=nullptr;}if(best>until){gNow=until;return;}if(best>gNow)gNow=best;if(bt){bt->pend=false;auto f=bt->f;void*a=bt->p0,*b=bt->p1;spawn([=]{f(a,b);});continue;}cur=bc;swapcontext(&mainc,&bc->c);cur=nullptr;
 if(bc->done){for(size_t i=0;i<cos.size();++i)if(cos[i]==bc){cos.erase(cos.begin()+i);break;}delete bc;}}}
static void wait(double s){run(gNow+(uint64_t)(s*1e9));}
static void press(double hold){say(">>> user %s Power (%.0f ms)",hold>.6?"HOLDS":"taps",hold*1000);keyDown=true;wait(hold);keyDown=false;}
static int bad;static const char*st(){bool on=!opd2515_buttons_is_screen_off();return on?(sbAwake?"LIT, usable":"PANEL ON + BLACK FRAMES (desync)"):(sbAwake?"PANEL OFF, SpringBoard awake (desync)":"off, locked");}
static void expect(bool lit,const char*what){bool on=!opd2515_buttons_is_screen_off();bool ok=on==lit&&sbAwake==lit;if(!ok)++bad;printf("  [%s] %-46s -> %s\n",ok?"PASS":"FAIL",what,st());}
int main(int c,char**v){int s=atoi(v[1]);gVerbose=c>2;if(getenv("LOCKFB"))args["lock-fallback"]=1;t0=gNow;spawn([]{opd2515_backlight27_probe();native_buttons_set_sink(sink,nullptr);opd2515_input_bridge_start();});wait(1);t0=gNow;
 auto touch=[]{say(">>> false touch-wake");spawn([]{opd2515_buttons_wake_by_touch();});};
 switch(s){
 case 1:puts("S1 normal lock / wake, 3 rounds");for(int i=0;i<3;++i){press(.08);wait(3);expect(false,"tap: screen should be off");press(.08);wait(3);expect(true,"tap: screen should be on");}break;
 case 2:puts("S2 touch-wake and a Power tap land together, then keep tapping");press(.08);wait(2);touch();wait(.25);press(.08);wait(3);{bool lit=false;expect(lit,"after the race: off and in sync");}for(int i=0;i<4;++i){bool want=i%2==0;press(.08);wait(3);expect(want,want?"tap: should light and stay on":"tap: should turn off");}break;
 case 3:puts("S3 same race, then HOLD 0.8 s (what the user found works)");press(.08);wait(2);touch();wait(.25);press(.08);wait(3);press(.8);wait(3);expect(true,"hold: stays lit");break;
 case 4:puts("S4 slow SpringBoard lock (900 ms)");lockMs=900;press(.08);wait(3);expect(false,"tap: off");press(.08);wait(3);expect(true,"tap: on");break;
 case 5:puts("S5 stale 0-brightness right after wake");press(.08);wait(3);staleZero=true;press(.08);wait(3);expect(true,"wake must not be blanked again");break;
 case 6:puts("S6 stale 0 and slow wake (SpringBoard needs 700 ms)");press(.08);wait(3);staleZero=true;wakeMs=700;press(.08);wait(3);expect(true,"wake must not be blanked again");break;
 case 7:puts("S7 quick double tap: on then off within 300 ms");press(.08);wait(3);press(.08);wait(.2);press(.08);wait(3);expect(false,"off and in sync");press(.08);wait(3);expect(true,"next tap lights");break;
 case 8:puts("S8 false touch-wake only");press(.08);wait(2);touch();wait(3);expect(true,"lit and in sync (this is what touch-wake=0 removes)");press(.08);wait(3);expect(false,"tap: off");break;
 case 9:{double gap=atof(v[2])/1000;gVerbose=c>3;if(c>4)lockMs=atoi(v[4]);if(c>5)wakeMs=atoi(v[5]);
  press(.08);wait(3); if(gap>=0){touch();wait(gap);press(.08);}else{spawn([=]{IOSleep((unsigned)(-gap*1000));say(">>> false touch-wake");opd2515_buttons_wake_by_touch();});press(.08);}
  wait(4);bool on=!opd2515_buttons_is_screen_off();bool s0=on==sbAwake;int flashes=0;say("state: %s",st());
  for(int i=0;i<4;++i){bool before=!opd2515_buttons_is_screen_off()&&sbAwake;press(.08);wait(3);bool now=!opd2515_buttons_is_screen_off()&&sbAwake;say("state: %s",st());if(now==before)++flashes;}
  printf("%d %d\n",s0?1:0,flashes);return 0;}
 }return bad?1:0;}
