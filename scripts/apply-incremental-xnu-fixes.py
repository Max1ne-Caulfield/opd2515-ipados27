#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Idempotent incremental XNU C-only patcher for OPD2515 iPadOS 27.0.1 (xnu-12377.121.6).
Touches ONLY 7 .c files (ZERO .h headers -> zero full XNU rebuild):
  1. bsd/vfs/vfs_subr.c       (native_union_identity + native_union_visflags + mount_fillfsids)
  2. bsd/vfs/vfs_syscalls.c   (single-volume root union identity + MNT_ROOTFS visflags, replacing partial !OSX statfs fsid hack)
  3. bsd/vfs/vfs_vnops.c      (vn_stat_noauth st_dev unification)
  4. bsd/vfs/vfs_attrlist.c   (getattrlist / getattrlistbulk header-free thread-local bulk mount + DEVID/FSID/REALDEVID/REALFSID)
  5. bsd/vfs/kpi_vfs.c        (vnode_getattr va_fsid/va_fsid64/va_devid unification; keeps vfs_flags MNT_UNION intact for kern_exec.c)
  6. bsd/kern/proc_info.c     (fill_vnodeinfo vi_fsid unification)
  7. bsd/kern/kern_memorystatus.c (512 MiB floor for unixnu-sapd, 256 MiB floor for unixnu-anisetted)
"""
import argparse
import pathlib
import sys


def replace_once(text: str, old: str, new: str, label: str) -> str:
    if new in text:
        return text
    cnt = text.count(old)
    if cnt != 1:
        raise RuntimeError(f"[{label}] expected 1 match, found {cnt}")
    return text.replace(old, new, 1)


def patch_vfs_subr(text: str) -> str:
    if "native_union_identity(" in text and "native_union_visflags(" in text:
        return text

    text = replace_once(
        text,
        "static int\nmount_fillfsids(fsid_t *fsidlst, int count)\n{\n\tstruct mount *mp;\n\tint actual = 0;\n\n\tactual = 0;\n\tmount_list_lock();\n\tTAILQ_FOREACH(mp, &mountlist, mnt_list) {\n\t\tif (actual < count) {",
        "mount_t native_union_identity(mount_t mp);\n\nstatic int\nmount_fillfsids(fsid_t *fsidlst, int count)\n{\n\tstruct mount *mp;\n\tint actual = 0;\n\n\tactual = 0;\n\tmount_list_lock();\n\tTAILQ_FOREACH(mp, &mountlist, mnt_list) {\n\t\tif (native_union_identity(mp) != mp) {\n\t\t\tcontinue;\n\t\t}\n\t\tif (actual < count) {",
        "vfs_subr:mount_fillfsids",
    )

    text = replace_once(
        text,
        "\t*actual = 0;\n\tmount_list_lock();\n\tTAILQ_FOREACH(mp, &mountlist, mnt_list) {\n\t\t(*actual)++;",
        "\t*actual = 0;\n\tmount_list_lock();\n\tTAILQ_FOREACH(mp, &mountlist, mnt_list) {\n\t\tif (native_union_identity(mp) != mp) {\n\t\t\tcontinue;\n\t\t}\n\t\t(*actual)++;",
        "vfs_subr:mount_getvfscnt",
    )

    text = replace_once(
        text,
        "static int\nsysctl_vfs_ctlbyfsid(__unused struct sysctl_oid *oidp, void *arg1, int arg2,\n    struct sysctl_req *req)",
        "uint32_t native_union_visflags(mount_t mp);\n\nstatic int\nsysctl_vfs_ctlbyfsid(__unused struct sysctl_oid *oidp, void *arg1, int arg2,\n    struct sysctl_req *req)",
        "vfs_subr:sysctl_decl",
    )

    text = replace_once(
        text,
        "\t\t\tstruct user64_statfs *sfs = &sfsbuf->osfs64;\n\n\t\t\tbzero(sfs, sizeof(*sfs));\n\t\t\tsfs->f_flags = mp->mnt_flag & MNT_VISFLAGMASK;",
        "\t\t\tstruct user64_statfs *sfs = &sfsbuf->osfs64;\n\n\t\t\tbzero(sfs, sizeof(*sfs));\n\t\t\tsfs->f_flags = native_union_visflags(mp);",
        "vfs_subr:osfs64_visflags",
    )

    text = replace_once(
        text,
        "\t\t\tlong temp;\n\n\t\t\tbzero(sfs, sizeof(*sfs));\n\t\t\tsfs->f_flags = mp->mnt_flag & MNT_VISFLAGMASK;",
        "\t\t\tlong temp;\n\n\t\t\tbzero(sfs, sizeof(*sfs));\n\t\t\tsfs->f_flags = native_union_visflags(mp);",
        "vfs_subr:osfs32_visflags",
    )

    tail = """
mount_t
native_union_identity(mount_t mp)
{
\tmount_t top = rootvnode != NULLVP ? rootvnode->v_mount : NULL;
\tif (mp != NULL && top != NULL && top != mp && (top->mnt_flag & MNT_UNION) && top->mnt_vnodecovered != NULLVP &&
\t    top->mnt_vnodecovered->v_mount == mp && (mp->mnt_flag & MNT_ROOTFS)) {
\t\treturn top;
\t}
\treturn mp;
}

uint32_t
native_union_visflags(mount_t mp)
{
\tuint32_t flags = mp->mnt_flag & MNT_VISFLAGMASK;
\tvnode_t covered = mp->mnt_vnodecovered;

\tif ((mp->mnt_flag & MNT_UNION) && covered != NULLVP && (covered->v_flag & VROOT) && covered->v_mount != NULL &&
\t    (covered->v_mount->mnt_flag & MNT_ROOTFS)) {
\t\tflags |= MNT_ROOTFS;
\t}
\treturn flags;
}
"""
    if not text.endswith("\n"):
        text += "\n"
    return text + tail


def patch_vfs_syscalls(text: str) -> str:
    text = replace_once(
        text,
        "/* ARGSUSED */\nint\nstatfs(proc_t p, struct statfs_args *uap, __unused int32_t *retval)",
        "extern uint32_t native_union_visflags(mount_t mp);\nextern mount_t native_union_identity(mount_t mp);\n#define NATIVE_UNION_IDENTITY(mp) native_union_identity(mp)\n\n/* ARGSUSED */\nint\nstatfs(proc_t p, struct statfs_args *uap, __unused int32_t *retval)",
        "vfs_syscalls:decls",
    )

    text = replace_once(
        text,
        "\tvp = nd.ni_vp;\n\tmp = vp->v_mount;\n\tnameidone(&nd);\n\n\terror = statfs_internal(p, mp, uap->buf);",
        "\tvp = nd.ni_vp;\n\tmp = NATIVE_UNION_IDENTITY(vp->v_mount);\n\tnameidone(&nd);\n\n\terror = statfs_internal(p, mp, uap->buf);",
        "vfs_syscalls:statfs",
    )

    text = replace_once(
        text,
        "\tAUDIT_ARG(vnpath_withref, vp, ARG_VNODE1);\n\n\tmp = vp->v_mount;\n\tif (!mp) {\n\t\terror = EBADF;\n\t\tgoto out_vnode;\n\t}",
        "\tAUDIT_ARG(vnpath_withref, vp, ARG_VNODE1);\n\n\tmp = NATIVE_UNION_IDENTITY(vp->v_mount);\n\tif (!mp) {\n\t\terror = EBADF;\n\t\tgoto out_vnode;\n\t}",
        "vfs_syscalls:fstatfs",
    )

    old_statfs64_hack = """\tsfs->f_fsid = vsfs->f_fsid;
\t/*
\t * The SystemOS volume is a union over the root volume, and an Apple device has their files on one system partition: BaseBoard's
\t * BSPathExistsOnSystemPartition compares this number for /System with the one for a daemon's executable. Report one number.
\t * macOS reports the root volume as the union instead (macos-union-one-volume.patch, native_union_identity).
\t */
#if !XNU_TARGET_OS_OSX
\tif ((mp->mnt_flag & MNT_UNION) && mp->mnt_vnodecovered != NULLVP && (mp->mnt_vnodecovered->v_flag & VROOT) &&
\t    (mp->mnt_vnodecovered->v_mount->mnt_flag & MNT_ROOTFS)) {
\t\tsfs->f_fsid = mp->mnt_vnodecovered->v_mount->mnt_vfsstat.f_fsid;
\t}
#endif
\tsfs->f_owner = vsfs->f_owner;
\tsfs->f_type = mp->mnt_vtable->vfc_typenum;
\tsfs->f_flags = mp->mnt_flag & MNT_VISFLAGMASK;"""

    new_statfs64_clean = """\tsfs->f_fsid = vsfs->f_fsid;
\tsfs->f_owner = vsfs->f_owner;
\tsfs->f_type = mp->mnt_vtable->vfc_typenum;
\tsfs->f_flags = native_union_visflags(mp);"""

    text = replace_once(text, old_statfs64_hack, new_statfs64_clean, "vfs_syscalls:vfs_get_statfs64")

    text = replace_once(
        text,
        "\tvp = ndp->ni_vp;\n\tmp = vp->v_mount;\n\tnameidone(ndp);",
        "\tvp = ndp->ni_vp;\n\tmp = NATIVE_UNION_IDENTITY(vp->v_mount);\n\tnameidone(ndp);",
        "vfs_syscalls:statfs64",
    )

    text = replace_once(
        text,
        "\tAUDIT_ARG(vnpath_withref, vp, ARG_VNODE1);\n\n\tmp = vp->v_mount;\n\tif (!mp) {\n\t\terror = EBADF;\n\t\tgoto out;\n\t}",
        "\tAUDIT_ARG(vnpath_withref, vp, ARG_VNODE1);\n\n\tmp = NATIVE_UNION_IDENTITY(vp->v_mount);\n\tif (!mp) {\n\t\terror = EBADF;\n\t\tgoto out;\n\t}",
        "vfs_syscalls:fstatfs64",
    )

    text = replace_once(
        text,
        "\tint error, my_size;\n\tvfs_context_t ctx = vfs_context_current();\n\n\tif (fstp->sfsp && fstp->count < fstp->maxcount) {",
        "\tint error, my_size;\n\tvfs_context_t ctx = vfs_context_current();\n\n\tif (NATIVE_UNION_IDENTITY(mp) != mp) {\n\t\treturn VFS_RETURNED;\n\t}\n\tif (fstp->sfsp && fstp->count < fstp->maxcount) {",
        "vfs_syscalls:getfsstat_cb",
    )

    text = replace_once(
        text,
        "\tstruct statfs64 sfs;\n\tint error;\n\n\tif (fstp->sfsp && fstp->count < fstp->maxcount) {",
        "\tstruct statfs64 sfs;\n\tint error;\n\n\tif (NATIVE_UNION_IDENTITY(mp) != mp) {\n\t\treturn VFS_RETURNED;\n\t}\n\tif (fstp->sfsp && fstp->count < fstp->maxcount) {",
        "vfs_syscalls:getfsstat64_cb",
    )

    text = replace_once(
        text,
        "\t\tstruct user64_statfs sfs;\n\t\tmy_size = copy_size = sizeof(sfs);\n\t\tbzero(&sfs, my_size);\n\t\tsfs.f_flags = mp->mnt_flag & MNT_VISFLAGMASK;",
        "\t\tstruct user64_statfs sfs;\n\t\tmy_size = copy_size = sizeof(sfs);\n\t\tbzero(&sfs, my_size);\n\t\tsfs.f_flags = native_union_visflags(mp);",
        "vfs_syscalls:munge64_visflags",
    )

    text = replace_once(
        text,
        "\t\tmy_size = copy_size = sizeof(sfs);\n\t\tbzero(&sfs, my_size);\n\n\t\tsfs.f_flags = mp->mnt_flag & MNT_VISFLAGMASK;",
        "\t\tmy_size = copy_size = sizeof(sfs);\n\t\tbzero(&sfs, my_size);\n\n\t\tsfs.f_flags = native_union_visflags(mp);",
        "vfs_syscalls:munge32_visflags",
    )

    return text


def patch_vfs_vnops(text: str) -> str:
    text = replace_once(
        text,
        "#include <IOKit/IOBSD.h>\n#include <libkern/section_keywords.h>",
        "#include <IOKit/IOBSD.h>\n#include <libkern/section_keywords.h>\nextern mount_t native_union_identity(mount_t mp);",
        "vfs_vnops:decl",
    )

    text = replace_once(
        text,
        "\t} else {\n\t\tsb->st_dev = va.va_fsid;\n\t\tsb->st_ino = (ino_t)va.va_fileid;\n\t}\n\tmode = va.va_mode;",
        "\t} else {\n\t\tsb->st_dev = va.va_fsid;\n\t\tsb->st_ino = (ino_t)va.va_fileid;\n\t}\n\tif (native_union_identity(vp->v_mount) != vp->v_mount) {\n\t\tdev_t root_dev = native_union_identity(vp->v_mount)->mnt_vfsstat.f_fsid.val[0];\n\t\tif (isstat64 != 0) {\n\t\t\tsb64->st_dev = root_dev;\n\t\t} else {\n\t\t\tsb->st_dev = root_dev;\n\t\t}\n\t}\n\tmode = va.va_mode;",
        "vfs_vnops:vn_stat_noauth",
    )
    return text


def patch_vfs_attrlist(text: str) -> str:
    helper = """\tattrlist_pack_variable2(ab, source, count, NULL, 0);
}

extern mount_t native_union_identity(mount_t mp);

struct native_union_bulk_slot {
\tthread_t th;
\tmount_t mp;
};
static struct native_union_bulk_slot native_union_bulk_slots[32];

static void
native_union_bulk_set(mount_t mp)
{
\tthread_t self = current_thread();
\tfor (unsigned i = 0; i < 32; ++i) {
\t\tif (mp != NULL) {
\t\t\tthread_t expected = THREAD_NULL;
\t\t\tif (os_atomic_cmpxchg(&native_union_bulk_slots[i].th, expected, self, acq_rel)) {
\t\t\t\tos_atomic_store(&native_union_bulk_slots[i].mp, mp, release);
\t\t\t\treturn;
\t\t\t}
\t\t} else if (os_atomic_load(&native_union_bulk_slots[i].th, acquire) == self) {
\t\t\tos_atomic_store(&native_union_bulk_slots[i].mp, NULL, release);
\t\t\tos_atomic_store(&native_union_bulk_slots[i].th, THREAD_NULL, release);
\t\t\treturn;
\t\t}
\t}
}

static mount_t
native_union_bulk_get(void)
{
\tthread_t self = current_thread();
\tfor (unsigned i = 0; i < 32; ++i) {
\t\tif (os_atomic_load(&native_union_bulk_slots[i].th, acquire) == self) {
\t\t\treturn os_atomic_load(&native_union_bulk_slots[i].mp, acquire);
\t\t}
\t}
\treturn NULL;
}

static mount_t
native_union_pack_top(mount_t mp, vnode_t vp)
{
\tmount_t real = mp != NULL ? mp : vp != NULL ? vp->v_mount : native_union_bulk_get();
\tmount_t top = real != NULL ? native_union_identity(real) : NULL;

\treturn top != real ? top : NULL;
}"""

    text = replace_once(
        text,
        "\tattrlist_pack_variable2(ab, source, count, NULL, 0);\n}",
        helper,
        "vfs_attrlist:helpers",
    )

    text = replace_once(
        text,
        "\tattr_max_buffer = proc_support_long_paths(vfs_context_proc(ctx)) ?\n\t    ATTR_MAX_BUFFER_LONGPATHS : ATTR_MAX_BUFFER;\n\tmnt = vp->v_mount;",
        "\tattr_max_buffer = proc_support_long_paths(vfs_context_proc(ctx)) ?\n\t    ATTR_MAX_BUFFER_LONGPATHS : ATTR_MAX_BUFFER;\n\tmnt = native_union_identity(vp->v_mount);",
        "vfs_attrlist:volattr_mnt",
    )

    text = replace_once(
        text,
        "\t\tattrlist_pack_string(abp, cnp, cnl);\n\t\tabp->actual.commonattr |= ATTR_CMN_NAME;\n\t}\n\tif (alp->commonattr & ATTR_CMN_DEVID) {\n\t\tif (mp) { /* caller needs real devid */",
        "\t\tattrlist_pack_string(abp, cnp, cnl);\n\t\tabp->actual.commonattr |= ATTR_CMN_NAME;\n\t}\n\tconst mount_t union_top = native_union_pack_top(mp, vp);\n\tif (alp->commonattr & ATTR_CMN_DEVID) {\n\t\tif (union_top) {\n\t\t\tATTR_PACK4((*abp), union_top->mnt_vfsstat.f_fsid.val[0]);\n\t\t\tabp->actual.commonattr |= ATTR_CMN_DEVID;\n\t\t} else if (mp) { /* caller needs real devid */",
        "vfs_attrlist:cmn_devid",
    )

    text = replace_once(
        text,
        "\tif (alp->commonattr & ATTR_CMN_FSID) {\n\t\tif (mp) { /* caller needs real fsid */",
        "\tif (alp->commonattr & ATTR_CMN_FSID) {\n\t\tif (union_top) {\n\t\t\tATTR_PACK8((*abp), union_top->mnt_vfsstat.f_fsid);\n\t\t\tabp->actual.commonattr |= ATTR_CMN_FSID;\n\t\t} else if (mp) { /* caller needs real fsid */",
        "vfs_attrlist:cmn_fsid",
    )

    text = replace_once(
        text,
        "\t\tabp->actual.forkattr |= ATTR_CMNEXT_NOFIRMLINKPATH;\n\t}\n\n\tif (alp->forkattr & ATTR_CMNEXT_REALDEVID) {\n\t\tif (mp) {",
        "\t\tabp->actual.forkattr |= ATTR_CMNEXT_NOFIRMLINKPATH;\n\t}\n\n\tconst mount_t union_top = native_union_pack_top(mp, vp);\n\tif (alp->forkattr & ATTR_CMNEXT_REALDEVID) {\n\t\tif (union_top) {\n\t\t\tATTR_PACK4((*abp), union_top->mnt_vfsstat.f_fsid.val[0]);\n\t\t\tabp->actual.forkattr |= ATTR_CMNEXT_REALDEVID;\n\t\t} else if (mp) {",
        "vfs_attrlist:realdevid",
    )

    text = replace_once(
        text,
        "\tif (alp->forkattr & ATTR_CMNEXT_REALFSID) {\n\t\tif (mp) {",
        "\tif (alp->forkattr & ATTR_CMNEXT_REALFSID) {\n\t\tif (union_top) {\n\t\t\tATTR_PACK8((*abp), union_top->mnt_vfsstat.f_fsid);\n\t\t\tabp->actual.forkattr |= ATTR_CMNEXT_REALFSID;\n\t\t} else if (mp) {",
        "vfs_attrlist:realfsid",
    )

    text = replace_once(
        text,
        "\t\t\tut->uu_flag |= UT_KERN_RAGE_VNODES;\n\t\t\terror = VNOP_GETATTRLISTBULK(dvp, &al, va, auio, NULL,\n\t\t\t    options, &eofflag, &count, ctx);\n\t\t\tut->uu_flag &= ~UT_KERN_RAGE_VNODES;",
        "\t\t\tut->uu_flag |= UT_KERN_RAGE_VNODES;\n\t\t\tnative_union_bulk_set(dvp->v_mount);\n\t\t\terror = VNOP_GETATTRLISTBULK(dvp, &al, va, auio, NULL,\n\t\t\t    options, &eofflag, &count, ctx);\n\t\t\tnative_union_bulk_set(NULL);\n\t\t\tut->uu_flag &= ~UT_KERN_RAGE_VNODES;",
        "vfs_attrlist:bulk_vnop",
    )

    text = replace_once(
        text,
        "\t\tut->uu_flag |= UT_KERN_RAGE_VNODES;\n\t\terror = readdirattr(dvp, fvdata, auio, &al, options,\n\t\t    &count, &eofflag, ctx);\n\t\tut->uu_flag &= ~UT_KERN_RAGE_VNODES;",
        "\t\tut->uu_flag |= UT_KERN_RAGE_VNODES;\n\t\tnative_union_bulk_set(dvp->v_mount);\n\t\terror = readdirattr(dvp, fvdata, auio, &al, options,\n\t\t    &count, &eofflag, ctx);\n\t\tnative_union_bulk_set(NULL);\n\t\tut->uu_flag &= ~UT_KERN_RAGE_VNODES;",
        "vfs_attrlist:bulk_readdirattr",
    )

    return text


def patch_kpi_vfs(text: str) -> str:
    old = """\t    vap->va_vaflags & VA_REALFSID || !(vap->va_vaflags & VA_USEFSID))) {
\t\tVATTR_RETURN(vap, va_fsid, vp->v_mount->mnt_vfsstat.f_fsid.val[0]);
\t}

out:"""
    new = """\t    vap->va_vaflags & VA_REALFSID || !(vap->va_vaflags & VA_USEFSID))) {
\t\tVATTR_RETURN(vap, va_fsid, vp->v_mount->mnt_vfsstat.f_fsid.val[0]);
\t}
\tif (!(vap->va_vaflags & VA_REALFSID) && vp->v_mount != NULL) {
\t\textern mount_t native_union_identity(mount_t mp);
\t\tmount_t top = native_union_identity(vp->v_mount);
\t\tif (top != vp->v_mount) {
\t\t\tif (VATTR_IS_ACTIVE(vap, va_fsid)) {
\t\t\t\tVATTR_RETURN(vap, va_fsid, top->mnt_vfsstat.f_fsid.val[0]);
\t\t\t}
\t\t\tif (VATTR_IS_SUPPORTED(vap, va_fsid64)) {
\t\t\t\tvap->va_fsid64 = top->mnt_vfsstat.f_fsid;
\t\t\t}
\t\t\tif (VATTR_IS_SUPPORTED(vap, va_devid)) {
\t\t\t\tvap->va_devid = top->mnt_vfsstat.f_fsid.val[0];
\t\t\t}
\t\t}
\t}

out:"""
    return replace_once(text, old, new, "kpi_vfs:vnode_getattr")


def patch_proc_info(text: str) -> str:
    old = """\tif (vp->v_mount != dead_mountp) {
\t\tvinfo->vi_fsid = vp->v_mount->mnt_vfsstat.f_fsid;
\t} else {"""
    new = """\tif (vp->v_mount != dead_mountp) {
\t\textern mount_t native_union_identity(mount_t mp);
\t\tvinfo->vi_fsid = native_union_identity(vp->v_mount)->mnt_vfsstat.f_fsid;
\t} else {"""
    return replace_once(text, old, new, "proc_info:fill_vnodeinfo")


def patch_kern_memorystatus(text: str) -> str:
    old = """memstat_update_memlimit_locked(proc_t p, bool use_active)
{
\tbool ledger_needed = false;
\tLCK_MTX_ASSERT(&proc_list_mlock, LCK_MTX_ASSERT_OWNED);

\t/* Cache limit value */"""

    new = """memstat_update_memlimit_locked(proc_t p, bool use_active)
{
\tbool ledger_needed = false;
\tLCK_MTX_ASSERT(&proc_list_mlock, LCK_MTX_ASSERT_OWNED);

\t/* UniXNU auth daemons: Unicorn x86_64 + AOSKit/CoreFP needs >160 MiB dirty pages. */
\tconst char *bname = proc_best_name(p);
\tif (bname != NULL) {
\t\tint32_t floor_mb = 0;
\t\tif (strcmp(bname, "unixnu-sapd") == 0) {
\t\t\tfloor_mb = 512;
\t\t} else if (strncmp(bname, "unixnu-anisette", 15) == 0) {
\t\t\tfloor_mb = 256;
\t\t}
\t\tif (floor_mb > 0) {
\t\t\tif (p->p_memstat_memlimit_active > 0 && p->p_memstat_memlimit_active < floor_mb) {
\t\t\t\tp->p_memstat_memlimit_active = floor_mb;
\t\t\t}
\t\t\tif (p->p_memstat_memlimit_inactive > 0 && p->p_memstat_memlimit_inactive < floor_mb) {
\t\t\t\tp->p_memstat_memlimit_inactive = floor_mb;
\t\t\t}
\t\t}
\t}

\t/* Cache limit value */"""
    return replace_once(text, old, new, "kern_memorystatus:sapd_floor")


PATCHERS = [
    ("bsd/vfs/vfs_subr.c", patch_vfs_subr),
    ("bsd/vfs/vfs_syscalls.c", patch_vfs_syscalls),
    ("bsd/vfs/vfs_vnops.c", patch_vfs_vnops),
    ("bsd/vfs/vfs_attrlist.c", patch_vfs_attrlist),
    ("bsd/vfs/kpi_vfs.c", patch_kpi_vfs),
    ("bsd/kern/proc_info.c", patch_proc_info),
    ("bsd/kern/kern_memorystatus.c", patch_kern_memorystatus),
]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("xnu_root", type=pathlib.Path, help="Path to $TREE/.cache/xnu-work")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()

    changed = []
    for rel, fn in PATCHERS:
        p = args.xnu_root / rel
        if not p.is_file():
            raise FileNotFoundError(f"Missing XNU source file: {p}")
        orig = p.read_text(encoding="utf-8")
        updated = fn(orig)
        if updated != orig:
            changed.append(rel)
            if not args.dry_run:
                p.write_text(updated, encoding="utf-8", newline="\n")
        print(f"OK {rel} ({'MODIFIED' if updated != orig else 'ALREADY_APPLIED'})")

    print(f"Summary: {len(changed)}/{len(PATCHERS)} files updated (0 headers touched).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
