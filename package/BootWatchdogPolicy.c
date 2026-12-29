// SPDX-License-Identifier: MIT
// Explicit temporary bring-up policy for an unavailable watchdog backend.
// Runs after writable scratch Data mounts, before the unchanged launchd exec.
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/sysproto.h>
#include <sys/fcntl.h>
#include <sys/stat.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/dirent.h>
#include <sys/mount.h>
#include <kern/kalloc.h>
#include <pexpert/pexpert.h>

extern void boot_log_startup_result(const char *, int) __attribute__((weak_import));
extern void sm8845_usbcon_printf(const char *, ...) __printflike(1, 2) __attribute__((weak_import));
// kern_exec.c: the staged system apps' union view over /Applications (stage 5 = mounted and seen) and their one-time copy into Data.
extern volatile int native_staged_union_stage __attribute__((weak_import));
extern volatile int native_staged_union_status __attribute__((weak_import));
extern volatile int native_staged_apps_stage __attribute__((weak_import));
extern volatile int native_staged_apps_dirs __attribute__((weak_import));
extern volatile int native_staged_apps_files __attribute__((weak_import));
extern volatile int native_staged_apps_mib __attribute__((weak_import));
extern volatile int native_staged_apps_failed __attribute__((weak_import));
extern volatile int native_staged_apps_error __attribute__((weak_import));
// bind_vfsops.c: lets a boot-time bindfs mount pass without the entitlement of a user process.
extern volatile int native_bindfs_boot_mount __attribute__((weak_import));
static int policy_step(const char *stage, int result) {
 if (&boot_log_startup_result) boot_log_startup_result(stage, result);
 return result;
}
#define POLICY_CALL(stage, expression) (policy_step(stage " enter", 0), policy_step(stage " returned", (expression)))

static const char policy_head[] =
 "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
 "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
 "<plist version=\"1.0\"><dict>";
static const char policy_watchdogd[]="<key>com.apple.watchdogd</key><true/>";
// Bring-up isolation: hardware stacks show identityservicesd, contextstored and locationd in a
// cycle of synchronous XPC waits. A disabled job makes its Mach service lookups fail instead of hang.
// disable-jobs=<label>[,<label>...] (restricted label characters, bounded length).
static const char policy_tail[]="</dict></plist>\n";
// lite=1: jobs that only reach for the network, iCloud or the photo library and have nothing to do on this tablet (no radios, no accounts),
// all of which start at the first boot of a fresh Data and compete with SpringBoard for the CPU and for memory. The first three are the
// cycle of synchronous XPC waits the isolation work found. Labels are the ones in the target's own LaunchDaemons.
static const char lite_jobs[]=
 "com.apple.identityservicesd,com.apple.locationd,com.apple.CommCenter,"
 "com.apple.photoanalysisd,com.apple.mediaanalysisd,com.apple.mediastream.mstreamd,com.apple.icloud.searchpartyd,"
 "com.apple.findmy.findmybeaconingd,com.apple.familycircled,com.apple.financed,com.apple.softwareupdateservicesd,"
 "com.apple.ndoagent,com.apple.biomesyncd,com.apple.email.maild,com.apple.amsengagementd,com.apple.adid,com.apple.eyereliefd,"
 // Crash or respawn loops seen on hardware (int-176): fairplayd.A2 is KeepAlive and exits at once (22 launches in 6 minutes), passd crashes,
 // obliteration is a data-wipe daemon with nothing to do here. iconservicesagent also dies in CI::GLContext::init, but disabling it leaves
 // the icons missing (seen on hardware), so the usual lite policy keeps it enabled. coreduetd keeps one thread above 50 % of a core for the whole boot
 // (the kernel's "burning CPU" report in i480 to i556), holding a big core and the P domain at its top clock.
 "com.apple.fairplayd.A2,com.apple.passd,com.apple.mobile.obliteration,com.apple.coreduetd,"
 // Advice and statistics services with nothing to advise on here (untagged-3f2bd680: PerfPowerServices alone held 1.8 of 7 CPUs while it
 // wrote its power database, BackgroundShortcutRunner 0.3 to 0.5 all boot, duetexpertd 0.17 in Safari). Temporarily disabled to measure.
 "com.apple.PerfPowerServices,com.apple.PerfPowerServicesExtended,com.apple.perfpowermetricd,com.apple.siriinferenced,"
 "com.apple.siriknowledged,com.apple.siriactionsd,com.apple.duetexpertd,com.apple.modelcatalogd";
// lite=3: daily-driver power-saving profile for Wave 4+5 with Apple ID, iCloud, App Store, and Apple Music enabled.
// Keeps identityservicesd, adid, amsengagementd, icloud, and maild alive while still disabling CPU-hog telemetry,
// Siri indexing, and SEP-only fairplayd.A2 (which AppleAuthStore requires disabled).
static const char auth_lite_jobs[]=
 "com.apple.locationd,com.apple.CommCenter,"
 "com.apple.photoanalysisd,com.apple.mediaanalysisd,com.apple.mediastream.mstreamd,"
 "com.apple.findmy.findmybeaconingd,com.apple.financed,com.apple.softwareupdateservicesd,"
 "com.apple.ndoagent,com.apple.biomesyncd,com.apple.eyereliefd,"
 "com.apple.fairplayd.A2,com.apple.mobile.obliteration,com.apple.coreduetd,"
 "com.apple.aonsensed,com.apple.seputil,"
 "com.apple.PerfPowerServices,com.apple.PerfPowerServicesExtended,com.apple.perfpowermetricd,com.apple.siriinferenced,"
 "com.apple.siriknowledged,com.apple.duetexpertd,com.apple.modelcatalogd";
// The board's always-on switches (pexpert/gen/bootargs.c reads them after the command line, which wins), so the boot loader's line,
// at most 1000 bytes, carries only what changes between images: the staged system apps' view over /Applications (their icons), the
// data-protection class kept on the unencrypted Data volume (PosterBoard's wallpaper store), and the camera daemon off (no camera:
// it held a GPU client and wrote denied trace files every 5 s).
// The scheduler hygiene checks of a development kernel are off, as a shipping (release) kernel has none. Their default mode (2)
// panics: an interrupts-off window of 786 us in a work queue thread's priority change panicked the board (untagged-203fd45bf).
// Mode 1 (trace) reports only to kdebug and DTrace, which nothing on this board records, and keeps the whole measurement: every outermost
// preemption disable masks interrupts and takes a three-frame backtrace and a timestamp, every matching enable another timestamp
// (osfmk/arm/preemption_disable.c). The interrupt check of xnu-12377 takes a timestamp at every interrupt mask and unmask in any
// mode, as long as its static key is on (osfmk/arm/machine_routines_common.c; xnu-10063 takes it only while a mode is on). So both
// modes are 0 and validation_disables turns the two static keys off (0x10000 preemption, 0x40 interrupts; this takes a kernel whose
// static keys read the built-in arguments, otherwise only the modes apply). Its bit 0x1000 stops the development kernel from
// zero-filling every other page a process releases with madvise (madvise_free_debug_sometimes, osfmk/vm/vm_object.c), which a
// release kernel never does. The checks that find kernel defects (assertions 0x800, mapping list 0x4, process reference tracking
// 0x20000) stay on.
// The command line wins: validation_disables=0 sched_preemption_disable_debug_mode=1 interrupt-masked-debug-mode=1 traces again.
// macOS 27.3 also takes here the switches only its kernel reads, which do not fit the command line any more: userspace reads the
// scaled timebase itself, signatures are authenticated per block at first use, the cover touchpad takes a lone contact, the
// scheduler's two-cluster matrix, the boot payload's memory returned, the thermal probe (sampled every 100 ms) and the level macOS
// reads from it, the board clock, and AppleCredentialManager's software dispatcher (acm_fastsim=1, no SEP hardware). The Metal plugin reads its own switches from kern.bootargs, so they stay on the command line.
// gpu-owned-coherent=1 maps the GPU's own buffers on the IO-coherent path once the boot's coherence proof passes (GpuPowerProbe.cpp),
// and only then does the kernel report NativeAdrenoParamsOwnedCoherent. Turnip offers its cached coherent memory type on that flag
// alone, and the metal2vulkan runtime refuses a device without a HOST_VISIBLE, HOST_COHERENT and HOST_CACHED type: without the switch
// the plugin has no device and WindowServer aborts after waiting 30 s for one. gpu-owned-coherent=0 turns it off.
// vmm-hide names the processes that read kern.hv_vmm_present as 0 (UniXNU's macos-vmm-present-proc-filter patch; AMFI and every
// other reader still see /defaults/vmm-present): the Apple ID daemons adid, fairplayd, fairplaydeviceidentityd and akd then take the
// FairPlayIOKit and Anisette paths of a physical Mac. A kernel without the patch ignores it.
char PE_builtin_boot_args[]="owner-staged-apps=1 owner-dataprotect=1 uefi-watchdog=1 disable-jobs=com.apple.cameracaptured sched_preemption_disable_debug_mode=0 interrupt-masked-debug-mode=0 validation_disables=0x11040"
#if XNU_TARGET_OS_OSX
    " timebase-user=1 cs-lazy=1 keyboard-lone=1 armcpu-edge=1 boot-payload-release=1 thermal=1 thermal-ms=100 thermal-level=1 cpufreq-boost=1 board-clock=7 gpu-pool=0 acm_fastsim=1"
    " vmm-hide=adid,fairplayd,fairplaydeviceidentityd,akd"
    " gpu-owned-coherent=1 gpu-bundle-system=1 gop-timed-present=1 disable-watchdogd=1 offline-legacy-cpu-present=1"
#else
    " backlight=1 buttons=1 offline-key-events=1 aks=1 aks-sls=3"
    " offline-hid-input=1 offline-hid-home=1 touchprobe=2 touchspi=20 touch-hid=1 opd-dynvol=1"
    " dpu-hw-vblank=1 opd-dispidle=1 opd-quiet=1 opd-gpu-restart=1"
    " bluetooth=1 audio=5 vt-paravirt=1 opd-stage7=2 opd-fastchg=61"
    " ios-auth-compat=1 ios-store-compat=1 music-bridge=1"
    " vmm-hide=adid,fairplayd,fairplaydeviceidentityd,akd,appleaccountd,accountsd,Preferences,cdpd,cloudd,apsd,identityservicesd,mobileactivationd,familycircled,passd,ind,Setup,PurpleBuddy,AppStore,appstored,itunesstored,amsaccountsd,amsengagementd,bluetoothd,BlueTool,sharingd,rapportd,wifip2pd"
#endif
    ;
static char policy[2048],jobs[200],enable_jobs[200];
volatile int sheng_watchdog_policy_status=-1;

// setup=1 or data-reset=2 (the install entry's "show Hello" choice): remove Setup's completion flags once, so this boot shows the Hello page.
// iPadOS writes them again when Setup finishes, so later boots do not show it. Absent files are fine.
static int sheng_boot_setup_reset(proc_t p,uint64_t scratch) {
 static const char *const files[]={
  "/private/var/mobile/Library/Preferences/com.apple.purplebuddy.plist",
  "/private/var/mobile/Library/Preferences/com.apple.purplebuddy.notbackedup.plist"};
 for(unsigned i=0;i<sizeof(files)/sizeof(files[0]);++i) {
  int32_t result=0;
  int error=copyout(files[i],scratch,strlen(files[i])+1);
  if(error)return error;
  struct unlink_args rm={.path=scratch};
  error=unlink(p,&rm,&result);
  if(error && error!=ENOENT)return error;
 }
 return 0;
}

// Append one label with its launchd disabled state and advance past the comma.
static int append_job_state(const char **cursor,int disabled) {
 const char *c=*cursor,*e=c;while(*e && *e!=',')++e;
 if(e>c) {
  if(strlcat(policy,"<key>",sizeof(policy))>=sizeof(policy))return EINVAL;
  size_t at=strlen(policy);if(at+(size_t)(e-c)+1>=sizeof(policy))return EINVAL;
  memcpy(policy+at,c,(size_t)(e-c));policy[at+(size_t)(e-c)]=0;
  if(strlcat(policy,disabled?"</key><true/>":"</key><false/>",sizeof(policy))>=sizeof(policy))return EINVAL;
 }
 *cursor=*e?e+1:e;return 0;
}

static int append_job(const char **cursor) {return append_job_state(cursor,1);}

static const char zh_locale_plist[] =
 "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
 "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
 "<plist version=\"1.0\"><dict>\n"
 "<key>AppleLanguages</key><array><string>zh-Hans-CN</string><string>zh-Hans</string><string>en</string></array>\n"
 "<key>AppleLocale</key><string>zh_CN</string>\n"
 "<key>AppleLanguagesDidMigrate</key><string>24A446</string>\n"
 "<key>AppleLanguagesSchemaVersion</key><integer>4000</integer>\n"
 "<key>AppleKeyboards</key><array><string>zh_Hans-Pinyin@sw=Pinyin-Simplified;hw=Automatic</string><string>en_US@sw=QWERTY;hw=Automatic</string></array>\n"
 "<key>CAEnableDeepFramebuffer</key><false/>\n"
 "<key>CAEnableFramebufferCompression</key><false/>\n"
 "<key>CAEnableIOSurfaceCompression</key><false/>\n"
 "</dict></plist>\n";

static int opd2515_write_plist_file(proc_t p, uint64_t scratch, const char *path,
                                    const char *content, uid_t uid, gid_t gid) {
 char tmp_path[192];
 int tn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
 if (tn <= 0 || tn >= (int)sizeof(tmp_path) || strlen(path) >= 192) return ENAMETOOLONG;

 int32_t result = 0;
 int err = copyout(tmp_path, scratch, strlen(tmp_path) + 1);
 if (err) return err;
 struct open_args op = {.path = scratch, .flags = O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, .mode = 0644};
 err = open(p, &op, &result);
 if (err) return err;
 int fd = result;
 const size_t total = strlen(content);
 for (size_t sent = 0; sent < total;) {
  size_t piece = total - sent < 0x1f0 ? total - sent : 0x1f0;
  if ((err = copyout(content + sent, scratch + 0x200, piece))) break;
  struct write_args wr = {.fd = fd, .cbuf = scratch + 0x200, .nbyte = piece};
  user_ssize_t written = 0;
  if ((err = write(p, &wr, &written))) break;
  if (written != (user_ssize_t)piece) { err = EIO; break; }
  sent += piece;
 }
 if (!err) {
  struct fchown_args own = {.fd = fd, .uid = uid, .gid = gid};
  err = fchown(p, &own, &result);
 }
 if (!err) {
  struct fchmod_args mod = {.fd = fd, .mode = 0644};
  err = fchmod(p, &mod, &result);
 }
 if (!err) {
  struct fsync_args sy = {.fd = fd};
  err = fsync(p, &sy, &result);
 }
 {
  struct close_args cl = {.fd = fd};
  int cerr = sys_close(p, &cl, &result);
  if (!err) err = cerr;
 }
 if (!err) {
  err = copyout(tmp_path, scratch, strlen(tmp_path) + 1);
  if (!err) err = copyout(path, scratch + 0x100, strlen(path) + 1);
  if (!err) {
   struct rename_args rn = {.from = scratch, .to = scratch + 0x100};
   err = rename(p, &rn, &result);
  }
 }
 if (err) {
  if (copyout(tmp_path, scratch, strlen(tmp_path) + 1) == 0) {
   struct unlink_args rm = {.path = scratch};
   (void)unlink(p, &rm, &result);
  }
 }
 return err;
}

static int opd2515_existing_plist_keep(proc_t p, uint64_t scratch, const char *path) {
 int32_t result = 0;
 int err = copyout(path, scratch, strlen(path) + 1);
 if (err) return 1;
 struct open_args ck = {.path = scratch, .flags = O_RDONLY | O_NOFOLLOW, .mode = 0};
 err = open(p, &ck, &result);
 if (err == ENOENT) return 0;
 if (err) return 1;
 int fd = result;
 char head[16];
 struct read_args rd = {.fd = fd, .cbuf = scratch + 0x200, .nbyte = sizeof(head)};
 user_ssize_t nread = 0;
 int rerr = read(p, &rd, &nread);
 struct close_args cl = {.fd = fd};
 (void)sys_close(p, &cl, &result);
 if (rerr || nread <= 0) return 1;
 if (copyin(scratch + 0x200, head, (size_t)nread > sizeof(head) ? sizeof(head) : (size_t)nread)) return 1;
 if (nread >= 8 && memcmp(head, "bplist00", 8) == 0) return 1;
 return 1;
}

// One-shot default locale initializer: seeds Simplified Chinese (zh-Hans-CN / zh_CN)
// across mobile, root, and system-wide GlobalPreferences plists. A marker file keeps
// later user language choices untouched. Existing preference files are never overwritten.
static int opd2515_init_zh_hans_locale(proc_t p, uint64_t scratch) {
 int locale_zh = 1;
 PE_parse_boot_argn("locale-zh", &locale_zh, sizeof(locale_zh));
 if (locale_zh != 1) {
  if (&sm8845_usbcon_printf) sm8845_usbcon_printf("[boot] locale-zh-hans-3: disabled\r\n");
  return 0;
 }

 const char *marker = "/private/var/ngpu/locale-zh-hans-3";
 int32_t result = 0;
 int err = copyout(marker, scratch, strlen(marker) + 1);
 if (err) {
  if (&sm8845_usbcon_printf) sm8845_usbcon_printf("[boot] locale-zh-hans-3: copyout err=%d\r\n", err);
  return err;
 }
 struct open_args ck = {.path = scratch, .flags = O_RDONLY | O_NOFOLLOW, .mode = 0};
 if (open(p, &ck, &result) == 0) {
  struct close_args cl = {.fd = result};
  (void)sys_close(p, &cl, &result);
  if (&sm8845_usbcon_printf) sm8845_usbcon_printf("[boot] locale-zh-hans-3: already done\r\n");
  return 0;
 }

 static const char *const dirs[] = {
  "/private/var/mobile",
  "/private/var/mobile/Library",
  "/private/var/mobile/Library/Preferences",
  "/private/var/root",
  "/private/var/root/Library",
  "/private/var/root/Library/Preferences",
  "/private/var/preferences",
  "/private/var/ngpu",
 };
 for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i) {
  err = copyout(dirs[i], scratch, strlen(dirs[i]) + 1);
  if (err) continue;
  struct mkdir_args md = {.path = scratch, .mode = 0755};
  int derr = mkdir(p, &md, &result);
  if (derr && derr != EEXIST) {
   printf("opd2515 locale mkdir %s failed: %d\n", dirs[i], derr);
  }
 }

 static const char *const stales[] = {
  "/private/var/mobile/Library/Preferences/.GlobalPreferences_m.plist",
  "/private/var/root/Library/Preferences/.GlobalPreferences_m.plist",
 };
 for (unsigned i = 0; i < sizeof(stales) / sizeof(stales[0]); ++i) {
  if (copyout(stales[i], scratch, strlen(stales[i]) + 1) == 0) {
   struct unlink_args rm = {.path = scratch};
   (void)unlink(p, &rm, &result);
  }
 }

 int merr = 0, rerr = 0, serr = 0;
 if (!opd2515_existing_plist_keep(p, scratch, "/private/var/mobile/Library/Preferences/.GlobalPreferences.plist"))
  merr = opd2515_write_plist_file(
   p, scratch, "/private/var/mobile/Library/Preferences/.GlobalPreferences.plist",
   zh_locale_plist, 501, 501);
 if (!opd2515_existing_plist_keep(p, scratch, "/private/var/root/Library/Preferences/.GlobalPreferences.plist"))
  rerr = opd2515_write_plist_file(
   p, scratch, "/private/var/root/Library/Preferences/.GlobalPreferences.plist",
   zh_locale_plist, 0, 0);
 if (!opd2515_existing_plist_keep(p, scratch, "/private/var/preferences/.GlobalPreferences.plist"))
  serr = opd2515_write_plist_file(
   p, scratch, "/private/var/preferences/.GlobalPreferences.plist",
   zh_locale_plist, 0, 0);

 int mkerr = -1;
 if (merr == 0 && rerr == 0 && serr == 0) {
  mkerr = copyout(marker, scratch, strlen(marker) + 1);
  if (!mkerr) {
   struct open_args mk = {.path = scratch, .flags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, .mode = 0644};
   mkerr = open(p, &mk, &result);
   if (!mkerr) {
    struct close_args cl = {.fd = result};
    mkerr = sys_close(p, &cl, &result);
   } else if (mkerr == EEXIST) {
    mkerr = 0;
   }
  }
 }
 printf("opd2515 locale-zh-hans-3: mobile=%d root=%d sys=%d marker=%d\n", merr, rerr, serr, mkerr);
 if (&sm8845_usbcon_printf) {
  sm8845_usbcon_printf("[boot] locale-zh-hans-3: mobile=%d root=%d sys=%d marker=%d\r\n",
                       merr, rerr, serr, mkerr);
 }
 return merr ? merr : (rerr ? rerr : (serr ? serr : (mkerr > 0 ? mkerr : 0)));
}

#ifdef VNODE_LOOKUP_NOFOLLOW_ANY
#define OPD_LOOKUP_NOFOLLOW VNODE_LOOKUP_NOFOLLOW_ANY
#else
#define OPD_LOOKUP_NOFOLLOW VNODE_LOOKUP_NOFOLLOW
#endif

static int opd2515_path_is_dir(const char *path) {
 vfs_context_t ctx = vfs_context_current();
 vnode_t vp = NULLVP;
 int err = vnode_lookup(path, OPD_LOOKUP_NOFOLLOW, &vp, ctx);
 if (err) return 0;
 const int isdir = vnode_isdir(vp);
 vnode_put(vp);
 return isdir;
}

static int opd2515_init_shanghai_timezone(proc_t p, uint64_t scratch) {
 int tz = 1;
 PE_parse_boot_argn("tz-shanghai", &tz, sizeof(tz));
 if (tz == 0) return 0;
 const char *marker = "/private/var/ngpu/tz-shanghai-1";
 const char *zone = "/usr/share/zoneinfo.default/Asia/Shanghai";
 const char *localtime = "/private/etc/localtime";
 const char *tmp = "/private/etc/localtime.opd2515.tmp";
 int32_t result = 0;
 int err = copyout(marker, scratch, strlen(marker) + 1);
 if (err) return err;
 struct open_args ck = {.path = scratch, .flags = O_RDONLY | O_NOFOLLOW, .mode = 0};
 if (open(p, &ck, &result) == 0) {
  struct close_args cl = {.fd = result};
  (void)sys_close(p, &cl, &result);
  return 0;
 }
 if (!opd2515_path_is_dir("/usr/share/zoneinfo.default")) return 0;
 if (copyout(zone, scratch, strlen(zone) + 1)) return 0;
 {
  struct open_args zo = {.path = scratch, .flags = O_RDONLY | O_NOFOLLOW, .mode = 0};
  int zerr = open(p, &zo, &result);
  if (zerr) return 0;
  struct close_args cl = {.fd = result};
  (void)sys_close(p, &cl, &result);
 }
 char current[192];
 current[0] = 0;
 int missing = 0;
 if (copyout(localtime, scratch, strlen(localtime) + 1) == 0) {
  struct readlink_args rl = {.path = scratch, .buf = scratch + 0x200, .count = 191};
  int nread = 0;
  int lerr = readlink(p, &rl, &nread);
  if (lerr == ENOENT) missing = 1;
  else if (!lerr && nread > 0 && nread < 191 && copyin(scratch + 0x200, current, (size_t)nread) == 0) current[nread] = 0;
  else return 0;
 } else return 0;
 const int utc = missing ||
  strcmp(current, "/usr/share/zoneinfo.default/UTC") == 0 ||
  strcmp(current, "/usr/share/zoneinfo.default/GMT") == 0 ||
  strcmp(current, "/usr/share/zoneinfo/UTC") == 0 ||
  strcmp(current, "/usr/share/zoneinfo/GMT") == 0 ||
  strcmp(current, "UTC") == 0 || strcmp(current, "GMT") == 0;
 if (!utc) return 0;
 if (copyout(tmp, scratch, strlen(tmp) + 1) == 0) {
  struct unlink_args rm = {.path = scratch};
  (void)unlink(p, &rm, &result);
 }
 if (copyout(zone, scratch, strlen(zone) + 1) || copyout(tmp, scratch + 0x100, strlen(tmp) + 1)) return EFAULT;
 struct symlink_args sl = {.path = scratch, .link = scratch + 0x100};
 err = symlink(p, &sl, &result);
 if (err) return err;
 if (copyout(tmp, scratch, strlen(tmp) + 1) || copyout(localtime, scratch + 0x100, strlen(localtime) + 1)) return EFAULT;
 struct rename_args rn = {.from = scratch, .to = scratch + 0x100};
 err = rename(p, &rn, &result);
 if (err) return err;
 if (copyout("/private/var/ngpu", scratch, strlen("/private/var/ngpu") + 1) == 0) {
  struct mkdir_args md = {.path = scratch, .mode = 0755};
  (void)mkdir(p, &md, &result);
 }
 err = copyout(marker, scratch, strlen(marker) + 1);
 if (!err) {
  struct open_args mk = {.path = scratch, .flags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, .mode = 0644};
  err = open(p, &mk, &result);
  if (!err) { struct close_args cl = {.fd = result}; err = sys_close(p, &cl, &result); }
  else if (err == EEXIST) err = 0;
 }
 return err;
}

static int opd2515_rerun_migration_once(proc_t p, uint64_t scratch) {
 int rerun = 0;
 PE_parse_boot_argn("rerun-migration", &rerun, sizeof(rerun));
 if (rerun != 1) return 0;
 static const char *const dirs[] = {
  "/private/var/containers",
  "/private/var/containers/Data",
  "/private/var/containers/Data/Application",
  "/private/var/containers/Shared",
  "/private/var/containers/Shared/AppGroup",
 };
 int32_t result = 0;
 for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i) {
  if (copyout(dirs[i], scratch, strlen(dirs[i]) + 1)) return EFAULT;
  struct mkdir_args md = {.path = scratch, .mode = 0755};
  int merr = mkdir(p, &md, &result);
  if (merr && merr != EEXIST) return merr;
  if (!opd2515_path_is_dir(dirs[i])) return ENOTDIR;
 }
 const char *mig = "/private/var/mobile/Library/Preferences/com.apple.migration.plist";
 if (copyout(mig, scratch, strlen(mig) + 1)) return EFAULT;
 struct unlink_args rm = {.path = scratch};
 int uerr = unlink(p, &rm, &result);
 return (uerr == ENOENT) ? 0 : uerr;
}

static int opd2515_list_dir_names(const char *path, char (*names)[128], unsigned max, unsigned *found, int *truncated) {
 vfs_context_t ctx = vfs_context_current();
 vnode_t vp = NULLVP;
 *found = 0;
 if (truncated) *truncated = 0;
 int err = vnode_lookup(path, OPD_LOOKUP_NOFOLLOW, &vp, ctx);
 if (err) return err;
 if (!vnode_isdir(vp)) {
  vnode_put(vp);
  return ENOTDIR;
 }
 char *buffer = kalloc_data(4096, Z_WAITOK);
 uio_t uio = buffer ? uio_create(1, 0, UIO_SYSSPACE, UIO_READ) : NULL;
 if (!uio) {
  if (buffer) kfree_data(buffer, 4096);
  vnode_put(vp);
  return ENOMEM;
 }
 const size_t min_rec = __builtin_offsetof(struct dirent, d_name);
 int eof = 0;
 while (!eof && *found < max) {
  uio_reset(uio, uio_offset(uio), UIO_SYSSPACE, UIO_READ);
  uio_addiov(uio, CAST_USER_ADDR_T(buffer), 4096);
  int entries = 0;
  err = VNOP_READDIR(vp, uio, 0, &eof, &entries, ctx);
  if (err) break;
  size_t used = (size_t)(4096 - uio_resid(uio));
  if (!used) break;
  size_t at = 0;
  for (; at + min_rec <= used && *found < max;) {
   const struct dirent *entry = (const struct dirent *)(buffer + at);
   if (entry->d_reclen < min_rec || entry->d_reclen > used - at) {
    err = EIO;
    break;
   }
   const size_t max_name = entry->d_reclen - min_rec;
   if (entry->d_namlen >= max_name) {
    err = EIO;
    break;
   }
   const int dot = entry->d_namlen > 0 && entry->d_name[0] == '.' &&
    (entry->d_namlen == 1 || (entry->d_namlen == 2 && entry->d_name[1] == '.'));
   if (!dot && entry->d_namlen > 0) {
    if (entry->d_namlen < 128) {
     memcpy(names[*found], entry->d_name, entry->d_namlen);
     names[(*found)++][entry->d_namlen] = 0;
    } else if (truncated) {
     *truncated = 1;
    }
   }
   at += entry->d_reclen;
  }
  if (!err && at < used && truncated) *truncated = 1;
  if (err) break;
 }
 if (!eof && truncated) *truncated = 1;
 uio_free(uio);
 kfree_data(buffer, 4096);
 vnode_put(vp);
 return err;
}

// Bounded-depth recursive delete (no symlink traversal; paths kept strictly < 384 B in scratch+0x000).
static int opd2515_rm_tree(proc_t p, uint64_t scratch, const char *path, int depth, int *removed) {
 if (depth > 8 || strlen(path) >= 384) return ENAMETOOLONG;
 vfs_context_t ctx = vfs_context_current();
 vnode_t vp = NULLVP;
 int err = vnode_lookup(path, OPD_LOOKUP_NOFOLLOW, &vp, ctx);
 if (err == ENOENT) return 0;
 if (err) return err;
 const bool is_dir = vnode_isdir(vp);
 const bool is_lnk = vnode_islnk(vp);
 vnode_put(vp);
 int32_t result = 0;
 if (is_lnk || !is_dir) {
  err = copyout(path, scratch, strlen(path) + 1);
  if (err) return err;
  struct unlink_args rm = {.path = scratch};
  err = unlink(p, &rm, &result);
  if (!err && removed) (*removed)++;
  return err == ENOENT ? 0 : err;
 }
 char (*names)[128] = kalloc_data(64 * 128, Z_WAITOK);
 char *child = kalloc_data(384, Z_WAITOK);
 if (!names || !child) {
  if (names) kfree_data(names, 64 * 128);
  if (child) kfree_data(child, 384);
  return ENOMEM;
 }
 int first_err = 0;
 for (int batch = 0; batch < 64; ++batch) {
  unsigned count = 0;
  int truncated = 0;
  int lerr = opd2515_list_dir_names(path, names, 64, &count, &truncated);
  if (lerr == ENOENT) break;
  if (lerr) {
   if (!first_err) first_err = lerr;
   break;
  }
  if (count == 0) {
   if (truncated && !first_err) first_err = ENAMETOOLONG;
   break;
  }
  for (unsigned i = 0; i < count; ++i) {
   int n = snprintf(child, 384, "%s/%s", path, names[i]);
   if (n <= 0 || n >= 384) {
    if (!first_err) first_err = ENAMETOOLONG;
    continue;
   }
   int cerr = opd2515_rm_tree(p, scratch, child, depth + 1, removed);
   if (cerr && !first_err) first_err = cerr;
  }
  if (!truncated || first_err) break;
 }
 kfree_data(child, 384);
 kfree_data(names, 64 * 128);
 if (first_err) return first_err;
 err = copyout(path, scratch, strlen(path) + 1);
 if (err) return err;
 struct rmdir_args rmd = {.path = scratch};
 err = rmdir(p, &rmd, &result);
 if (!err && removed) (*removed)++;
 return err == ENOENT ? 0 : err;
}

// One-shot icon cache invalidation so iconservicesagent regenerates sidebar icons cleanly with CPU rendering.
// Includes /private/var/folders/zz (UID 240 _iconservices cache), strictly matching com.apple.iconservices{,.store} only.
static int opd2515_reset_icon_cache_once(proc_t p, uint64_t scratch) {
 const char *marker = "/private/var/ngpu/icon-cache-reset-6";
 int32_t result = 0;
 int err = copyout(marker, scratch, strlen(marker) + 1);
 if (err) {
  if (&sm8845_usbcon_printf) sm8845_usbcon_printf("[boot] icon-cache-reset-6: copyout err=%d\r\n", err);
  return err;
 }
 struct open_args ck = {.path = scratch, .flags = O_RDONLY | O_NOFOLLOW, .mode = 0};
 if (open(p, &ck, &result) == 0) {
  struct close_args cl = {.fd = result};
  (void)sys_close(p, &cl, &result);
  if (&sm8845_usbcon_printf) sm8845_usbcon_printf("[boot] icon-cache-reset-6: already done\r\n");
  return 0;
 }
 if (!opd2515_path_is_dir("/private/var/containers")) {
  if (&sm8845_usbcon_printf) sm8845_usbcon_printf("[boot] icon-cache-reset-6: containers missing\r\n");
  return ENOTDIR;
 }
 int removed = 0;
 int zz_removed = 0;
 int purge_err = 0;
 static const char *const targets[] = {
  "/private/var/db/unixnu/icon-cache-build",
  "/Library/Caches/com.apple.iconservices.store",
  "/private/var/mobile/Library/Caches/com.apple.iconservices.store",
  "/private/var/mobile/Library/Caches/com.apple.iconservices",
  "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library/Caches/com.apple.IconsCache",
 };
 for (unsigned i = 0; i < sizeof(targets) / sizeof(targets[0]); ++i) {
  int terr = opd2515_rm_tree(p, scratch, targets[i], 0, &removed);
  if (terr && !purge_err) purge_err = terr;
 }
 char (*buckets)[128] = kalloc_data(32 * 128, Z_WAITOK);
 char (*subs)[128] = kalloc_data(256 * 128, Z_WAITOK);
 char *pbuf = kalloc_data(384, Z_WAITOK);
 if (!buckets || !subs || !pbuf) {
  if (!purge_err) purge_err = ENOMEM;
 } else {
  unsigned nb = 0;
  int btrunc = 0;
  int berr = opd2515_list_dir_names("/private/var/folders", buckets, 32, &nb, &btrunc);
  if (berr && berr != ENOENT && !purge_err) purge_err = berr;
  if (btrunc && !purge_err) purge_err = ENOSPC;
  if (berr == 0) {
   for (unsigned i = 0; i < nb; ++i) {
    const int is_zz = (strcmp(buckets[i], "zz") == 0);
    int bn = snprintf(pbuf, 384, "/private/var/folders/%s", buckets[i]);
    if (bn <= 0 || bn >= 384) {
     if (!purge_err) purge_err = ENAMETOOLONG;
     continue;
    }
    unsigned ns = 0;
    int strunc = 0;
    int serr = opd2515_list_dir_names(pbuf, subs, 256, &ns, &strunc);
    if (serr && serr != ENOENT && !purge_err) purge_err = serr;
    if (strunc && !purge_err) purge_err = ENOSPC;
    if (serr != 0) continue;
    for (unsigned j = 0; j < ns; ++j) {
     static const char *const subdirs[] = {"C", "0"};
     static const char *const leaf[] = {"com.apple.iconservices", "com.apple.iconservices.store"};
     for (unsigned s = 0; s < 2; ++s) {
      for (unsigned k = 0; k < 2; ++k) {
       int ln = snprintf(pbuf, 384, "/private/var/folders/%s/%s/%s/%s",
                         buckets[i], subs[j], subdirs[s], leaf[k]);
       if (ln <= 0 || ln >= 384) {
        if (!purge_err) purge_err = ENAMETOOLONG;
        continue;
       }
       const int before = removed;
       int lerr = opd2515_rm_tree(p, scratch, pbuf, 0, &removed);
       if (is_zz && removed > before) zz_removed += (removed - before);
       if (lerr && !purge_err) purge_err = lerr;
      }
     }
    }
   }
  }
 }
 if (pbuf) kfree_data(pbuf, 384);
 if (subs) kfree_data(subs, 256 * 128);
 if (buckets) kfree_data(buckets, 32 * 128);

 err = purge_err;
 if (!err) {
  if (copyout("/private/var/ngpu", scratch, strlen("/private/var/ngpu") + 1) == 0) {
   struct mkdir_args md = {.path = scratch, .mode = 0755};
   int merr = mkdir(p, &md, &result);
   if (merr && merr != EEXIST) {
    err = merr;
   }
  }
  if (!err) {
   err = copyout(marker, scratch, strlen(marker) + 1);
   if (!err) {
    struct open_args mk = {.path = scratch, .flags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, .mode = 0644};
    err = open(p, &mk, &result);
    if (!err) {
     struct close_args cl = {.fd = result};
     err = sys_close(p, &cl, &result);
    } else if (err == EEXIST) {
     err = 0;
    }
   }
  }
 }
 printf("opd2515 icon-cache-reset-6: removed=%d zz_removed=%d rc=%d\n", removed, zz_removed, err);
 if (&sm8845_usbcon_printf) {
  sm8845_usbcon_printf("[boot] icon-cache-reset-6: removed=%d zz_removed=%d rc=%d\r\n",
                       removed, zz_removed, err);
 }
 return err;
}

// Grey system apps ("Unable to Install"). With owner-staged-apps=1 the deletable system apps (Weather, Notes, ...) are built-in apps in
// /Applications, but installd (24A446, _discoverInfoForAppBundleID:) looks for a bundle container on Data first, so an empty placeholder
// container left by a data migration hides the working app, and installd refuses both to replace it (same version: "Rejecting downgrade
// of system/internal app") and to remove it ("is a built in app and cannot be uninstalled"). Command line only, off by default:
//   placeholder-clean=1  move such placeholder containers aside, into Application.placeholders.bak next to their old place
//   placeholder-clean=2  show an empty directory over /System/Library/AppPlaceholders for this boot (a mount, nothing is written there)
//   placeholder-clean=3  both
// A container is moved only when all of this holds: its only .app has an Info.plist, holds no Mach-O file, and an app bundle of the same
// name is present in /Applications. Everything else stays, so apps the owner installed are never touched. Nothing is deleted.
#define OPD_BUNDLES "/private/var/containers/Bundle/Application"
#define OPD_BUNDLES_ASIDE "/private/var/containers/Bundle/Application.placeholders.bak"
#define OPD_PLACEHOLDERS "/System/Library/AppPlaceholders"
#define OPD_EMPTY "/private/var/ngpu/empty"
#define OPD_PC_NAMES 256

// The type of the file at PATH itself (a symbolic link is not followed), or VNON.
static enum vtype opd2515_file_type(const char *path) {
 vnode_t vp = NULLVP;
 if (vnode_lookup(path, OPD_LOOKUP_NOFOLLOW, &vp, vfs_context_current())) return VNON;
 const enum vtype type = vnode_vtype(vp);
 vnode_put(vp);
 return type;
}

// 1: PATH is a regular file that starts like a Mach-O file, 0: it is not, -1: it could not be read.
static int opd2515_is_macho(const char *path) {
 vfs_context_t ctx = vfs_context_current();
 vnode_t vp = NULLVP;
 if (vnode_lookup(path, OPD_LOOKUP_NOFOLLOW, &vp, ctx)) return -1;
 int answer = 0;
 if (vnode_vtype(vp) == VREG) {
  uint32_t magic = 0;
  int resid = 0;
  const int err = vn_rdwr(UIO_READ, vp, (caddr_t)&magic, (int)sizeof(magic), 0, UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx), &resid,
                          vfs_context_proc(ctx));
  if (err) answer = -1;
  else if (!resid) answer = magic == 0xfeedfacfu || magic == 0xfeedfaceu || magic == 0xbebafecau || magic == 0xbfbafecau;
 }
 vnode_put(vp);
 return answer;
}

static int opd2515_mkdir(proc_t p, uint64_t scratch, const char *path) {
 int32_t result = 0;
 int err = copyout(path, scratch, strlen(path) + 1);
 if (err) return err;
 struct mkdir_args md = {.path = scratch, .mode = 0755};
 err = mkdir(p, &md, &result);
 return err == EEXIST ? (opd2515_file_type(path) == VDIR ? 0 : ENOTDIR) : err;
}

// Looks at one bundle container: 1 = placeholder of a built-in app, 0 = leave it alone. APP receives the name of its .app (or stays empty).
// NAMES holds OPD_PC_NAMES entries, PATH 512 bytes.
static int opd2515_placeholder_of_builtin(const char *container, char (*names)[128], char *path, char *app, size_t app_size) {
 unsigned found = 0;
 int truncated = 0;
 app[0] = 0;
 snprintf(path, 512, OPD_BUNDLES "/%s", container);
 if (opd2515_list_dir_names(path, names, OPD_PC_NAMES, &found, &truncated) || truncated) return 0;
 for (unsigned i = 0; i < found; ++i) {
  const size_t length = strlen(names[i]);
  if (length <= 4 || strcmp(names[i] + length - 4, ".app")) continue;
  if (app[0]) return 0;                                   // two bundles: not a container of installd's
  strlcpy(app, names[i], app_size);
 }
 if (!app[0]) return 0;
 snprintf(path, 512, "/Applications/%s/Info.plist", app);
 if (opd2515_file_type(path) != VREG) return 0;           // no working app to fall back to
 snprintf(path, 512, OPD_BUNDLES "/%s/%s/Info.plist", container, app);
 if (opd2515_file_type(path) != VREG) return 0;
 snprintf(path, 512, OPD_BUNDLES "/%s/%s", container, app);
 if (opd2515_list_dir_names(path, names, OPD_PC_NAMES, &found, &truncated) || truncated) return 0;
 for (unsigned i = 0; i < found; ++i) {
  snprintf(path, 512, OPD_BUNDLES "/%s/%s/%s", container, app, names[i]);
  if (opd2515_is_macho(path)) return 0;                   // an executable, or a file that cannot be read: a real app
 }
 return 1;
}

static int opd2515_move_placeholders(proc_t p, uint64_t scratch, unsigned *seen, unsigned *moved) {
 *seen = *moved = 0;
 if (opd2515_file_type(OPD_BUNDLES) != VDIR) return 0;    // nothing was ever installed
 char (*containers)[128] = kalloc_data(OPD_PC_NAMES * 128, Z_WAITOK);
 char (*names)[128] = kalloc_data(OPD_PC_NAMES * 128, Z_WAITOK);
 char *path = kalloc_data(512, Z_WAITOK);
 char *app = kalloc_data(128, Z_WAITOK);
 int first_err = 0, truncated = 0;
 unsigned count = 0;
 if (!containers || !names || !path || !app) {
  first_err = ENOMEM;
 } else {
  first_err = opd2515_list_dir_names(OPD_BUNDLES, containers, OPD_PC_NAMES, &count, &truncated);
  if (!first_err && truncated) first_err = ENOSPC;        // more than the table holds: those listed are still handled
  *seen = count;
  for (unsigned i = 0; i < count; ++i) {
   if (!opd2515_placeholder_of_builtin(containers[i], names, path, app, 128)) {
    if (&sm8845_usbcon_printf) sm8845_usbcon_printf("[boot] placeholder-clean: keep %s\r\n", app[0] ? app : "(no app)");
    continue;
   }
   int err = opd2515_mkdir(p, scratch, OPD_BUNDLES_ASIDE);
   if (!err) {
    snprintf(path, 512, OPD_BUNDLES "/%s", containers[i]);
    err = copyout(path, scratch, strlen(path) + 1);
   }
   if (!err) {
    snprintf(path, 512, OPD_BUNDLES_ASIDE "/%s", containers[i]);
    err = copyout(path, scratch + 0x200, strlen(path) + 1);
   }
   if (!err) {
    int32_t result = 0;
    struct rename_args rn = {.from = scratch, .to = scratch + 0x200};
    err = rename(p, &rn, &result);
   }
   if (!err) (*moved)++;
   else if (!first_err) first_err = err;
   if (&sm8845_usbcon_printf) sm8845_usbcon_printf("[boot] placeholder-clean: move %s rc=%d\r\n", app, err);
  }
 }
 if (app) kfree_data(app, 128);
 if (path) kfree_data(path, 512);
 if (names) kfree_data(names, OPD_PC_NAMES * 128);
 if (containers) kfree_data(containers, OPD_PC_NAMES * 128);
 return first_err;
}

// The scratch page's cache-mount slots at +0x400, +0x500 and +0x600 stay as they are: the mount arguments use +0x800..+0x9ff.
static int opd2515_mask_placeholders(proc_t p, uint64_t scratch) {
 char (*names)[128] = NULL;
 unsigned found = 0;
 int truncated = 0;
 if (!&native_bindfs_boot_mount) return ENOTSUP;
 if (opd2515_file_type(OPD_PLACEHOLDERS) != VDIR) return ENOENT;
 int err = opd2515_mkdir(p, scratch, "/private/var/ngpu");
 if (!err) err = opd2515_mkdir(p, scratch, OPD_EMPTY);
 if (err) return err;
 names = kalloc_data(8 * 128, Z_WAITOK);
 if (!names) return ENOMEM;
 err = opd2515_list_dir_names(OPD_EMPTY, names, 8, &found, &truncated);
 if (!err && (found || truncated)) err = ENOTEMPTY;
 struct mount_args request = {.type = scratch + 0x800, .path = scratch + 0x820, .flags = MNT_RDONLY, .data = scratch + 0x900};
 if (!err) err = copyout("bindfs", request.type, sizeof("bindfs"));
 if (!err) err = copyout(OPD_PLACEHOLDERS, request.path, sizeof(OPD_PLACEHOLDERS));
 if (!err) err = copyout(OPD_EMPTY, request.data, sizeof(OPD_EMPTY));
 if (!err) {
  int32_t result = 0;
  native_bindfs_boot_mount = 1;
  err = mount(p, &request, &result);
  native_bindfs_boot_mount = 0;
 }
 if (!err) {
  err = opd2515_list_dir_names(OPD_PLACEHOLDERS, names, 8, &found, &truncated);
  if (!err && (found || truncated)) err = EBUSY;          // mounted, but the old entries still show
 }
 kfree_data(names, 8 * 128);
 return err;
}

static void opd2515_app_placeholders(proc_t p, uint64_t scratch) {
 const int stage = &native_staged_union_stage ? native_staged_union_stage : 0;
 const int status = &native_staged_union_status ? native_staged_union_status : -1;
 if (&sm8845_usbcon_printf) {
  sm8845_usbcon_printf("[boot] apps-fix-1: union=%d/%d copy=%d dirs=%d files=%d mib=%d fail=%d err=%d\r\n", stage, status,
                       &native_staged_apps_stage ? native_staged_apps_stage : 0, &native_staged_apps_dirs ? native_staged_apps_dirs : 0,
                       &native_staged_apps_files ? native_staged_apps_files : 0, &native_staged_apps_mib ? native_staged_apps_mib : 0,
                       &native_staged_apps_failed ? native_staged_apps_failed : 0, &native_staged_apps_error ? native_staged_apps_error : 0);
 }
 int clean = 0;
 PE_parse_boot_argn("placeholder-clean", &clean, sizeof(clean));
 if (clean < 1 || clean > 3) return;
 unsigned seen = 0, moved = 0;
 int move_rc = 0, mask_rc = 0;
 if (stage != 5 || status) {
  move_rc = mask_rc = ENXIO;                              // without the union the placeholders are all there is: leave them
 } else {
  if (clean & 1) move_rc = opd2515_move_placeholders(p, scratch, &seen, &moved);
  if (clean & 2) mask_rc = opd2515_mask_placeholders(p, scratch);
 }
 if (&sm8845_usbcon_printf) {
  sm8845_usbcon_printf("[boot] placeholder-clean=%d: seen=%u moved=%u rc=%d mask rc=%d\r\n", clean, seen, moved, move_rc, mask_rc);
 }
}

// OPD2515 app-check diagnostic for the 24A446 union. Off by default.
// Names are fixed at build time. No container IDs, user paths or contents are emitted.
// The check runs before launchd. A file visible here is not proof of LaunchServices registration.
extern volatile int native_staged_union_stage __attribute__((weak_import));
extern volatile int native_staged_union_status __attribute__((weak_import));
extern volatile int native_staged_apps_stage __attribute__((weak_import));
#define OPD_AUDIT_MAX 512u
#define OPD_AUDIT_BUNDLE "/private/var/containers/Bundle/Application"
#define OPD_AUDIT_GROUP "/private/var/mobile/Containers/Shared/AppGroup"
static const char *const opd_audit_names[] = {
 "AegirProxyApp", "AppStore", "AppleTV", "AppleVisionProApp", "Books",
 "Calculator", "Camera", "Contacts", "EmojiPoster", "FaceTime",
 "Files", "FindMy", "Fitness", "Freeform", "Games",
 "GradientPoster", "Health", "HelloPoster", "Home", "Image Playground",
 "Journal", "KaleidoscopePosterApp", "Magnifier", "Maps", "Measure",
 "MobileCal", "MobileMail", "MobileNotes", "MobilePhone", "MobileSMS",
 "MobileSafari", "MobileStore", "MobileTimer", "Music", "News",
 "Passwords", "Photo Booth", "Photos", "Podcasts", "Preview",
 "PridePosterApp", "Reminders", "SequoiaTranslator", "Shortcuts", "SiriApp",
 "Stocks", "TVRemote", "Tips", "UnityPosterApp", "VoiceMemos",
 "Weather", "WeatherPosterApp",
};
enum { opd_audit_count = sizeof(opd_audit_names) / sizeof(opd_audit_names[0]) };
struct opd_audit_stats {
 unsigned count, placeholder, binary, unknown;
};
struct opd_audit_space {
 char roots[OPD_AUDIT_MAX][128], members[32][128], path[384];
 struct opd_audit_stats stats[opd_audit_count];
};
static int opd_audit_container_name(const char *s) {
 if (strlen(s) != 36) return 0;
 for (unsigned i = 0; i < 36; ++i) {
  const char c = s[i];
  if (i == 8 || i == 13 || i == 18 || i == 23) {if (c != '-') return 0;}
  else if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'))) return 0;
 }
 return 1;
}
// 1 present with expected type, 0 absent, negative errno if the result is unknown.
static int opd_audit_exists(const char *path, int dir) {
 vnode_t vp = NULLVP;
 int error = vnode_lookup(path, OPD_LOOKUP_NOFOLLOW, &vp, vfs_context_current());
 if (error) return error == ENOENT ? 0 : -error;
 int ok = dir ? vnode_isdir(vp) : vnode_isreg(vp);
 vnode_put(vp);
 return ok ? 1 : -EINVAL;
}
static void opd_audit_containers(struct opd_audit_space *s) {
 unsigned count = 0, invalid = 0;
 int trunc = 0;
 const int err = opd2515_list_dir_names(OPD_AUDIT_BUNDLE, s->roots, OPD_AUDIT_MAX, &count, &trunc);
 for (unsigned i = 0; !err && i < count; ++i) {
  const char *uuid = s->roots[i];
  if (!opd_audit_container_name(uuid)) {++invalid;continue;}
  unsigned n = 0;
  int clipped = 0;
  snprintf(s->path, sizeof(s->path), OPD_AUDIT_BUNDLE "/%s", uuid);
  if (opd2515_list_dir_names(s->path, s->members, 32u, &n, &clipped) || clipped) {++invalid;continue;}
  for (unsigned j = 0; j < n; ++j) {
   const size_t len = strlen(s->members[j]);
   if (len <= 4 || strcmp(s->members[j] + len - 4, ".app")) continue;
   s->members[j][len - 4] = 0;
   for (unsigned k = 0; k < opd_audit_count; ++k) {
    const char *name = opd_audit_names[k];
    if (strcmp(name, s->members[j])) continue;
    struct opd_audit_stats *r = &s->stats[k];
    ++r->count;
    snprintf(s->path, sizeof(s->path), OPD_AUDIT_BUNDLE "/%s/%s.app", uuid, name);
    if (opd_audit_exists(s->path, 1) != 1) {++r->unknown;break;}
    snprintf(s->path, sizeof(s->path), OPD_AUDIT_BUNDLE "/%s/%s.app/PlaceholderEntitlements.plist", uuid, name);
    int ph = opd_audit_exists(s->path, 0);
    snprintf(s->path, sizeof(s->path), OPD_AUDIT_BUNDLE "/%s/%s.app/%s", uuid, name, name);
    int executable = opd_audit_exists(s->path, 0);
    if (executable == 1) ++r->binary;
    else if (ph == 1 && executable == 0) ++r->placeholder;
    else ++r->unknown;
    break;
   }
  }
 }
 sm8845_usbcon_printf("[app-check] data count=%u skipped=%u truncated=%d rc=%d\r\n",count,invalid,trunc,err);
}
static void opd_audit_groups(struct opd_audit_space *s) {
 unsigned count = 0, found = 0, missing = 0, unknown = 0;
 int trunc = 0;
 int rc = opd2515_list_dir_names(OPD_AUDIT_GROUP, s->roots, OPD_AUDIT_MAX, &count, &trunc);
 for (unsigned i = 0; !rc && i < count; ++i) {
  const char *uuid = s->roots[i];
  if (!opd_audit_container_name(uuid)) {++unknown;continue;}
  snprintf(s->path, sizeof(s->path), OPD_AUDIT_GROUP "/%s", uuid);
  if (opd_audit_exists(s->path, 1) != 1) {++unknown;continue;}
  snprintf(s->path, sizeof(s->path), OPD_AUDIT_GROUP "/%s/File Provider Storage", uuid);
  const int type = opd_audit_exists(s->path, 1);
  if (type == 1) ++found; else if (!type) ++missing; else ++unknown;
 }
 sm8845_usbcon_printf("[app-check] groups count=%u fpDir=%u missing=%u unknown=%u truncated=%d rc=%d\r\n",
                      count,found,missing,unknown,trunc,rc);
}
static void opd_app_audit(int reset, int setup) {
 int opt = 0, rerun = 0;
 if (!PE_parse_boot_argn("opd-app-check", &opt, sizeof(opt)) || opt != 1 || !&sm8845_usbcon_printf) return;
 PE_parse_boot_argn("rerun-migration", &rerun, sizeof(rerun));
 if (reset || setup || rerun) {
  sm8845_usbcon_printf("[app-check] skipped setup/reset/migration\r\n");
  return;
 }
 sm8845_usbcon_printf("[app-check] stage=%d status=%d copy=%d\r\n", &native_staged_union_stage ? native_staged_union_stage : -1,
                      &native_staged_union_status ? native_staged_union_status : -1, &native_staged_apps_stage ? native_staged_apps_stage : -1);
 struct opd_audit_space *s = kalloc_data(sizeof(*s), Z_WAITOK);
 if (!s) {sm8845_usbcon_printf("[app-check] no memory\r\n");return;}
 memset(s, 0, sizeof(*s));
 opd_audit_containers(s);
 for (unsigned k = 0; k < opd_audit_count; ++k) {
  const char *name = opd_audit_names[k];
  struct opd_audit_stats *r = &s->stats[k];
  snprintf(s->path, sizeof(s->path), "/Applications/%s.app/Info.plist", name);
  int info = opd_audit_exists(s->path, 0);
  snprintf(s->path, sizeof(s->path), "/Applications/%s.app/%s", name, name);
  int binary = opd_audit_exists(s->path, 0);
  sm8845_usbcon_printf("[app-check] %s osInfo=%d osExe=%d data=%u ph=%u exe=%u unknown=%u\r\n",
                        name,info,binary,r->count,r->placeholder,r->binary,r->unknown);
 }
 opd_audit_groups(s);
 kfree_data(s, sizeof(*s));
}
#undef OPD_AUDIT_GROUP
#undef OPD_AUDIT_BUNDLE
#undef OPD_AUDIT_MAX

int sheng_boot_watchdog_policy(void *process, uint64_t scratch) {
 proc_t p=process;
 int enabled=0,error=0,fd=-1;int32_t result=0;
 PE_parse_boot_argn("disable-watchdogd",&enabled,sizeof(enabled));
 if(!PE_parse_boot_argn("disable-jobs",jobs,sizeof(jobs)))jobs[0]=0;jobs[sizeof(jobs)-1]=0;
 if(!PE_parse_boot_argn("enable-jobs",enable_jobs,sizeof(enable_jobs)))enable_jobs[0]=0;enable_jobs[sizeof(enable_jobs)-1]=0;
 int lite=0;PE_parse_boot_argn("lite",&lite,sizeof(lite));if(lite!=1 && lite!=2 && lite!=3)lite=0;
 if(enabled!=1)enabled=0;
 for(const char *c=enable_jobs;*c;++c)if(!((*c>='a'&&*c<='z')||(*c>='A'&&*c<='Z')||(*c>='0'&&*c<='9')||*c=='.'||*c=='-'||*c==','))return EINVAL;
 for(const char *c=jobs;*c;++c)if(!((*c>='a'&&*c<='z')||(*c>='A'&&*c<='Z')||(*c>='0'&&*c<='9')||*c=='.'||*c=='-'||*c==','))return EINVAL;
 int setup=0,reset=0;
 PE_parse_boot_argn("setup",&setup,sizeof(setup));
 PE_parse_boot_argn("data-reset",&reset,sizeof(reset));   // 2 = erase Data and show the Hello page; 1 = erase Data, Setup stays skipped
 if(reset==2)setup=1;
 if(setup==1 && (error=sheng_boot_setup_reset(p,scratch))) {
  sheng_watchdog_policy_status=error;
  printf("sheng setup flags reset failed: %d\n",error);
  return error;
 }
 if(setup==1)printf("sheng setup flags reset: Hello page on this boot\n");
 opd2515_app_placeholders(p, scratch);
 opd_app_audit(reset, setup);
 int loc_rc = opd2515_init_zh_hans_locale(p, scratch);
 int tz_rc = opd2515_init_shanghai_timezone(p, scratch);
 int mig_rc = opd2515_rerun_migration_once(p, scratch);
 int ico_rc = opd2515_reset_icon_cache_once(p, scratch);
 (void)loc_rc;
 (void)tz_rc;
 (void)mig_rc;
 (void)ico_rc;
 if(!enabled && !jobs[0] && !enable_jobs[0] && !lite)return 0;
 policy[0]=0;strlcat(policy,policy_head,sizeof(policy));
 if(enabled)strlcat(policy,policy_watchdogd,sizeof(policy));
 if(lite==1 || lite==2)for(const char *c=lite_jobs;*c;) {if((error=append_job(&c)))return error;}
 if(lite==3)for(const char *c=auth_lite_jobs;*c;) {if((error=append_job(&c)))return error;}
 if(lite==2) {
  const char *icon_agent="com.apple.iconservices.iconservicesagent";
  if((error=append_job(&icon_agent)))return error;
 }
 for(const char *c=jobs;*c;) {if((error=append_job(&c)))return error;}
 for(const char *c=enable_jobs;*c;) {if((error=append_job_state(&c,0)))return error;}
 strlcat(policy,policy_tail,sizeof(policy));
 const char *directory="/private/var/db/com.apple.xpc.launchd";
 const char *path="/private/var/db/com.apple.xpc.launchd/disabled.plist";
 if((error=copyout(directory,scratch,strlen(directory)+1)))goto done;
 struct mkdir_args md={.path=scratch,.mode=0755};
 error=POLICY_CALL("launch policy mkdir", mkdir(p,&md,&result));
 if(error && error!=EEXIST)goto done;
 if((error=copyout(path,scratch,strlen(path)+1)))goto done;
 // With persistent Data the previous boot's file is there: this policy is rewritten in place on every boot (it must follow the
 // boot arguments). Symlinks are still refused (O_NOFOLLOW) and the fstat check below insists on a root-owned regular file.
 struct open_args op={.path=scratch,.flags=O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW,.mode=0644};
 if((error=POLICY_CALL("launch policy open", open(p,&op,&result))))goto done;
 fd=result;
 // The scratch page keeps the cache-mount environment slots at +0x400, so the policy (the lite list makes it longer than 0x200 bytes) goes
 // out in pieces through the 0x200 bytes at +0x200.
 for(size_t sent=0,total=strlen(policy);sent<total;) {
  size_t piece=total-sent<0x1f0?total-sent:0x1f0;
  if((error=copyout(policy+sent,scratch+0x200,piece)))goto done;
  struct write_args wr={.fd=fd,.cbuf=scratch+0x200,.nbyte=piece};
  user_ssize_t written=0;
  if((error=POLICY_CALL("launch policy write", write(p,&wr,&written))))goto done;
  if(written!=(user_ssize_t)piece){error=EIO;goto done;}
  sent+=piece;
 }
 struct fchown_args owner={.fd=fd,.uid=0,.gid=0};
 if((error=POLICY_CALL("launch policy chown", fchown(p,&owner,&result))))goto done;
 struct fchmod_args mode={.fd=fd,.mode=0644};
 if((error=POLICY_CALL("launch policy chmod", fchmod(p,&mode,&result))))goto done;
 struct fsync_args sync={.fd=fd};
 if((error=POLICY_CALL("launch policy fsync", fsync(p,&sync,&result))))goto done;
 // Preserve the cache-mount environment slots at +0x400, +0x500, +0x600.
 struct fstat64_args sa={.fd=fd,.ub=scratch+0x800};struct stat64 st={0};
 if((error=POLICY_CALL("launch policy stat", sys_fstat64(p,&sa,&result))) || (error=copyin(sa.ub,&st,sizeof(st))))goto done;
 if(st.st_uid!=0 || st.st_gid!=0 || !S_ISREG(st.st_mode) || (st.st_mode&0777)!=0644 || st.st_size!=(off_t)(strlen(policy)))error=EINVAL;
 done:
 if(fd>=0){struct close_args cl={.fd=fd};int e=POLICY_CALL("launch policy close", sys_close(p,&cl,&result));if(!error)error=e;}
 // A real empty migration marker selects the qualified modern override loader.
 if(!error) {
  const char *marker="/private/var/db/com.apple.xpc.launchd/disabled.migrated";
  error=copyout(marker,scratch,strlen(marker)+1);
  if(!error) {
   struct open_args mark={.path=scratch,.flags=O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW,.mode=0644};
   error=POLICY_CALL("launch policy marker open", open(p,&mark,&result));
   if(!error){struct close_args cl={.fd=result};error=POLICY_CALL("launch policy close", sys_close(p,&cl,&result));}
   else if(error==EEXIST)error=0;
  }
 }
 sheng_watchdog_policy_status=error;
 if(lite==2 && !error)printf("sheng launch policy: disabled com.apple.iconservices.iconservicesagent\n");
 printf("sheng bring-up watchdogd launch policy: %d (hardware watchdog not implemented)\n",error);
 return error;
}
