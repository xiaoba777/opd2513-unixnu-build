// SPDX-License-Identifier: BSD-2-Clause-Patent
// The number of starts in a row that ended without a GPU (BaldurGpuWatch.h noneStays), one digit in a file on the Data volume: this
// tablet has nothing else that the kernel can write and a reset keeps. BaldurGpu.cpp asks while the firmware loader, which has just
// read its files, waits for it: the volume is mounted then. The calls are Sm8750Wifi's (WifiProfileFile.c), in the kernel's own context.
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/uio.h>
#include <sys/vnode.h>

namespace {
constexpr char kFile[] = "/private/var/db/baldur-gpu-none";

int move(bool write, char &digit) {
    const vfs_context_t ctx = vfs_context_kernel();
    vnode_t file = nullptr;
    if (const int error = vnode_open(kFile, write ? FWRITE | O_CREAT : FREAD, 0600, VNODE_LOOKUP_NOFOLLOW, &file, ctx)) return error;
    int left = 1;
    const int error = vn_rdwr(write ? UIO_WRITE : UIO_READ, file, &digit, 1, 0, UIO_SYSSPACE, IO_NOAUTH | (write ? IO_SYNC : 0),
                              vfs_context_ucred(ctx), &left, vfs_context_proc(ctx));
    const int closed = vnode_close(file, write ? FWRITE : FREAD, ctx);
    return error ? error : left ? EIO : closed;
}
} // namespace

// No file: none so far.
bool baldurGpuTriesRead(uint32_t *n) {
    char digit = 0;
    *n = 0;
    if (const int error = move(false, digit)) return error == ENOENT;
    if (digit < '0' || digit > '9') return false;
    *n = uint32_t(digit - '0');
    return true;
}
bool baldurGpuTriesWrite(uint32_t n) {
    char digit = char('0' + n);
    return n <= 9 && !move(true, digit);
}
