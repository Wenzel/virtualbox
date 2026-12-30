/* $Id$ */
/** @file
 * VMI - VBoxVMI server transport, Linux: a Unix domain socket (SOCK_SEQPACKET).
 */

/*
 * Copyright (C) 2026 Oracle and/or its affiliates.
 *
 * This file is part of VirtualBox base platform packages, as
 * available from https://www.virtualbox.org.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation, in version 3 of the
 * License.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <https://www.gnu.org/licenses>.
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */


/*********************************************************************************************************************************
*   Header Files                                                                                                                 *
*********************************************************************************************************************************/
#define LOG_GROUP LOG_GROUP_VM
#include "VMIInternal.h"
#include <VBox/vmm/vmapi.h>
#include <VBox/err.h>
#include <VBox/log.h>
#include <iprt/assert.h>
#include <iprt/dir.h>
#include <iprt/mem.h>
#include <iprt/path.h>
#include <iprt/string.h>

#include <errno.h>
#include <poll.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>


/*********************************************************************************************************************************
*   Structures and Typedefs                                                                                                      *
*********************************************************************************************************************************/
/**
 * The transport instance, Linux.  A connection is a socket descriptor.
 */
typedef struct VMIR3TRANSPORT
{
    /** The user mode VM handle. */
    PUVM            pUVM;
    /** The listening socket. */
    int             fdListen;
    /** Set once we bound the socket: only then is the file at pszPath ours. */
    bool            fBound;
    /** Device and inode of our socket file, so teardown never removes someone else's. */
    dev_t           devSock;
    ino_t           inoSock;
    /** Pipe for waking the server on an event or termination: [0] read, [1] write. */
    int             afdWakeup[2];
    /** The socket path. */
    const char     *pszPath;
    /** Message buffer, sized so that larger messages are detected (MSG_TRUNC). */
    uint8_t         abMsg[VMI_MSG_SIZE_MAX];
} VMIR3TRANSPORT;


/**
 * Checks that the socket's directory is private to us: owned by our euid, and
 * not writable by others unless sticky.  Otherwise another user could replace
 * the socket file under the client's feet.
 */
static int vmiR3CheckDir(PUVM pUVM, const char *pszDir)
{
    struct stat St;
    if (stat(pszDir, &St) != 0)
        return VMR3SetError(pUVM, RTErrConvertFromErrno(errno), RT_SRC_POS,
                            "VMI: Cannot stat the socket directory \"%s\" (errno=%d)", pszDir, errno);
    if (!S_ISDIR(St.st_mode))
        return VMR3SetError(pUVM, VERR_NOT_A_DIRECTORY, RT_SRC_POS, "VMI: \"%s\" is not a directory", pszDir);
    if (St.st_uid != geteuid())
        return VMR3SetError(pUVM, VERR_ACCESS_DENIED, RT_SRC_POS,
                            "VMI: The socket directory \"%s\" is owned by uid %u, not by the user running the VM",
                            pszDir, St.st_uid);
    if ((St.st_mode & (S_IWGRP | S_IWOTH)) && !(St.st_mode & S_ISVTX))
        return VMR3SetError(pUVM, VERR_ACCESS_DENIED, RT_SRC_POS,
                            "VMI: The socket directory \"%s\" is writable by group or others (mode %o)",
                            pszDir, St.st_mode & 07777);
    return VINF_SUCCESS;
}


/**
 * Handles a socket file already at pThis->pszPath: removed if stale (nobody
 * listening, e.g. left by a crashed VM process), an error otherwise.
 */
static int vmiR3RemoveStaleSocket(PVMIR3TRANSPORT pThis, struct sockaddr_un const *pAddr)
{
    PUVM pUVM = pThis->pUVM;
    struct stat St;
    if (lstat(pThis->pszPath, &St) != 0)
        return VINF_SUCCESS;
    if (!S_ISSOCK(St.st_mode))
        return VMR3SetError(pUVM, VERR_ALREADY_EXISTS, RT_SRC_POS, "VMI: \"%s\" exists and is not a socket", pThis->pszPath);

    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return VMR3SetError(pUVM, RTErrConvertFromErrno(errno), RT_SRC_POS, "VMI: socket failed (errno=%d)", errno);
    int rcConnect;
    do
        rcConnect = connect(fd, (struct sockaddr const *)pAddr, sizeof(*pAddr));
    while (rcConnect != 0 && errno == EINTR);
    int const iErr = errno;
    close(fd);
    if (rcConnect == 0)
        return VMR3SetError(pUVM, VERR_RESOURCE_IN_USE, RT_SRC_POS,
                            "VMI: The socket \"%s\" is in use by another process (another VM with the same VMI/SocketPath?)",
                            pThis->pszPath);
    if (iErr != ECONNREFUSED)
        return VMR3SetError(pUVM, RTErrConvertFromErrno(iErr), RT_SRC_POS,
                            "VMI: Cannot tell whether the socket \"%s\" is in use (errno=%d)", pThis->pszPath, iErr);
    LogRel(("VMI: Removing the stale socket %s\n", pThis->pszPath));
    if (unlink(pThis->pszPath) != 0 && errno != ENOENT)
        return VMR3SetError(pUVM, RTErrConvertFromErrno(errno), RT_SRC_POS,
                            "VMI: Failed to remove the stale socket \"%s\" (errno=%d)", pThis->pszPath, errno);
    return VINF_SUCCESS;
}


/**
 * Creates the listening socket at pThis->pszPath, mode 0600.
 *
 * @returns VBox status code, with the VM error set on failure.
 */
static int vmiR3Listen(PVMIR3TRANSPORT pThis)
{
    PUVM pUVM = pThis->pUVM;
    struct sockaddr_un Addr;
    RT_ZERO(Addr);
    Addr.sun_family = AF_UNIX;
    int rc = RTStrCopy(Addr.sun_path, sizeof(Addr.sun_path), pThis->pszPath);
    if (RT_FAILURE(rc))
        return VMR3SetError(pUVM, VERR_FILENAME_TOO_LONG, RT_SRC_POS,
                            "VMI: The socket path \"%s\" is longer than %zu bytes", pThis->pszPath, sizeof(Addr.sun_path) - 1);
    if (!RTPathStartsWithRoot(pThis->pszPath))
        return VMR3SetError(pUVM, VERR_PATH_IS_RELATIVE, RT_SRC_POS, "VMI: The socket path \"%s\" is not absolute",
                            pThis->pszPath);

    /* The default path's directory (<VBox user home>/vmi) may not exist yet. */
    char szDir[RTPATH_MAX];
    RTStrCopy(szDir, sizeof(szDir), pThis->pszPath);
    RTPathStripFilename(szDir);
    rc = RTDirCreateFullPath(szDir, 0700);
    if (RT_FAILURE(rc))
        return VMR3SetError(pUVM, rc, RT_SRC_POS, "VMI: Failed to create the directory \"%s\"", szDir);
    rc = vmiR3CheckDir(pUVM, szDir);
    if (RT_SUCCESS(rc))
        rc = vmiR3RemoveStaleSocket(pThis, &Addr);
    if (RT_FAILURE(rc))
        return rc;

    pThis->fdListen = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (pThis->fdListen < 0)
        return VMR3SetError(pUVM, RTErrConvertFromErrno(errno), RT_SRC_POS, "VMI: socket failed (errno=%d)", errno);
    /* Linux creates the socket file with the socket inode's mode (minus the umask),
       so the file is 0600 (or stricter) from the start, no chmod by path. */
    if (fchmod(pThis->fdListen, 0600) != 0)
        return VMR3SetError(pUVM, RTErrConvertFromErrno(errno), RT_SRC_POS, "VMI: fchmod failed (errno=%d)", errno);
    if (bind(pThis->fdListen, (struct sockaddr *)&Addr, sizeof(Addr)) != 0)
        return VMR3SetError(pUVM, RTErrConvertFromErrno(errno), RT_SRC_POS,
                            "VMI: Failed to bind \"%s\" (errno=%d)", pThis->pszPath, errno);
    pThis->fBound = true;

    struct stat St;
    if (lstat(pThis->pszPath, &St) != 0)
        return VMR3SetError(pUVM, RTErrConvertFromErrno(errno), RT_SRC_POS,
                            "VMI: Cannot stat \"%s\" after bind (errno=%d)", pThis->pszPath, errno);
    pThis->devSock = St.st_dev;
    pThis->inoSock = St.st_ino;
    if (St.st_mode & 077)
        return VMR3SetError(pUVM, VERR_ACCESS_DENIED, RT_SRC_POS,
                            "VMI: The socket \"%s\" was created with mode %o instead of 0600", pThis->pszPath, St.st_mode & 0777);

    if (listen(pThis->fdListen, 1) != 0)
        return VMR3SetError(pUVM, RTErrConvertFromErrno(errno), RT_SRC_POS,
                            "VMI: Failed to listen on \"%s\" (errno=%d)", pThis->pszPath, errno);
    return VINF_SUCCESS;
}


DECLHIDDEN(int) vmiR3TransportCreate(PUVM pUVM, const char *pszPath, PVMIR3TRANSPORT *ppTransport)
{
    PVMIR3TRANSPORT pThis = (PVMIR3TRANSPORT)RTMemAllocZ(sizeof(*pThis));
    if (!pThis)
        return VERR_NO_MEMORY;
    pThis->pUVM         = pUVM;
    pThis->fdListen     = -1;
    pThis->afdWakeup[0] = -1;
    pThis->afdWakeup[1] = -1;
    pThis->pszPath      = pszPath;

    int rc = vmiR3Listen(pThis);
    if (RT_SUCCESS(rc) && pipe2(pThis->afdWakeup, O_CLOEXEC | O_NONBLOCK) != 0)
        rc = VM_SET_ERROR_U(pUVM, RTErrConvertFromErrno(errno), "VMI: pipe2 failed");
    if (RT_SUCCESS(rc))
        *ppTransport = pThis;
    else
        vmiR3TransportDestroy(pThis);
    return rc;
}


DECLHIDDEN(void) vmiR3TransportDestroy(PVMIR3TRANSPORT pThis)
{
    if (pThis->fdListen >= 0)
        close(pThis->fdListen);
    if (pThis->fBound)
    {
        /* Only if the file is still the one we bound. */
        struct stat St;
        if (   lstat(pThis->pszPath, &St) == 0
            && S_ISSOCK(St.st_mode)
            && St.st_dev == pThis->devSock
            && St.st_ino == pThis->inoSock)
            unlink(pThis->pszPath);
    }
    if (pThis->afdWakeup[0] >= 0)
        close(pThis->afdWakeup[0]);
    if (pThis->afdWakeup[1] >= 0)
        close(pThis->afdWakeup[1]);
    RTMemFree(pThis);
}


DECLHIDDEN(void) vmiR3TransportWakeup(PVMIR3TRANSPORT pThis)
{
    char ch = 0;
    ssize_t cbWritten;
    do
        cbWritten = write(pThis->afdWakeup[1], &ch, 1);
    while (cbWritten < 0 && errno == EINTR);
    /* EAGAIN: the pipe is full, so a wakeup is pending already. */
    if (cbWritten < 0 && errno != EAGAIN)
        LogRel(("VMI: Cannot wake the server thread up: errno=%d\n", errno));
}


DECLHIDDEN(int) vmiR3TransportWait(PVMIR3TRANSPORT pThis, VMIR3CONN hClient, bool fAccept, int cMsTimeout, uint32_t *pfEvents)
{
    *pfEvents = 0;

    struct pollfd aFds[3];
    aFds[0].fd = pThis->afdWakeup[0];
    aFds[1].fd = fAccept ? pThis->fdListen : -1; /* poll ignores negative descriptors */
    aFds[2].fd = (int)hClient;
    for (unsigned i = 0; i < RT_ELEMENTS(aFds); i++)
    {
        aFds[i].events  = POLLIN;
        aFds[i].revents = 0;
    }

    int cReady = poll(aFds, RT_ELEMENTS(aFds), cMsTimeout);
    if (cReady < 0)
    {
        int const iErr = errno;
        if (iErr == EINTR)
            return VINF_SUCCESS;
        LogRel(("VMI: poll failed: errno=%d, server stopped\n", iErr));
        return RTErrConvertFromErrno(iErr);
    }

    if (aFds[0].revents)
    {
        char abWake[64];
        while (read(pThis->afdWakeup[0], abWake, sizeof(abWake)) > 0)
            { /* Drain the nonblocking pipe. */ }
        *pfEvents |= VMIR3TRANSPORT_EVT_WAKEUP;
    }
    if (aFds[1].revents)
        *pfEvents |= VMIR3TRANSPORT_EVT_ACCEPT;
    if (aFds[2].revents)
        *pfEvents |= VMIR3TRANSPORT_EVT_CLIENT;
    return VINF_SUCCESS;
}


DECLHIDDEN(int) vmiR3TransportAccept(PVMIR3TRANSPORT pThis, PVMIR3CONN phConn, uint32_t *pidProcess, int *prcPeer)
{
    int fd;
    do
        fd = accept4(pThis->fdListen, NULL, NULL, SOCK_CLOEXEC);
    while (fd < 0 && errno == EINTR);
    if (fd < 0)
    {
        int const iErr = errno;
        LogRelMax(32, ("VMI: accept failed: errno=%d\n", iErr));
        if (iErr == EMFILE || iErr == ENFILE || iErr == ENOBUFS || iErr == ENOMEM)
            return VERR_OUT_OF_RESOURCES;
        return RTErrConvertFromErrno(iErr);
    }

    /* Bound every send, so a client that doesn't read cannot block the server. */
    struct timeval Tv;
    Tv.tv_sec  = VMI_SEND_TIMEOUT_MS / 1000;
    Tv.tv_usec = (VMI_SEND_TIMEOUT_MS % 1000) * 1000;
    struct ucred Cred;
    RT_ZERO(Cred);
    socklen_t    cbCred = sizeof(Cred);
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &Tv, sizeof(Tv)) != 0)
    {
        int const iErr = errno;
        close(fd);
        return RTErrConvertFromErrno(iErr);
    }
    *prcPeer = VINF_SUCCESS;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &Cred, &cbCred) != 0)
        *prcPeer = RTErrConvertFromErrno(errno);
    else if (Cred.uid != geteuid())
    {
        LogRelMax(32, ("VMI: Refused client pid %d: uid %u is not ours\n", Cred.pid, Cred.uid));
        *prcPeer = VERR_ACCESS_DENIED;
    }
    *pidProcess = (uint32_t)Cred.pid;
    *phConn     = fd;
    return VINF_SUCCESS;
}


DECLHIDDEN(int) vmiR3TransportSend(VMIR3CONN hConn, VMIMSGHDR const *pHdr, void const *pvBody, size_t cbBody)
{
    /* Header and body as one record, without copying them together. */
    struct iovec aIov[2];
    aIov[0].iov_base = (void *)pHdr;
    aIov[0].iov_len  = sizeof(*pHdr);
    aIov[1].iov_base = (void *)pvBody;
    aIov[1].iov_len  = cbBody;
    struct msghdr Msg;
    RT_ZERO(Msg);
    Msg.msg_iov    = aIov;
    Msg.msg_iovlen = RT_ELEMENTS(aIov);

    ssize_t cbSent;
    do
        cbSent = sendmsg((int)hConn, &Msg, MSG_NOSIGNAL);
    while (cbSent < 0 && errno == EINTR);
    if (cbSent == (ssize_t)pHdr->cbMsg)
        return VINF_SUCCESS;
    if (cbSent >= 0)
        return VERR_NET_PROTOCOL_ERROR;
    if (errno == EAGAIN) /* SO_SNDTIMEO expired (EWOULDBLOCK is the same on Linux) */
    {
        LogRel(("VMI: The client doesn't read its replies\n"));
        return VERR_TIMEOUT;
    }
    return RTErrConvertFromErrno(errno);
}


DECLHIDDEN(size_t) vmiR3TransportRecv(PVMIR3TRANSPORT pThis, VMIR3CONN hConn, uint8_t const **ppbMsg)
{
    /* MSG_TRUNC makes recv return the real size of an oversized message. */
    ssize_t cbMsg;
    do
        cbMsg = recv((int)hConn, pThis->abMsg, sizeof(pThis->abMsg), MSG_TRUNC);
    while (cbMsg < 0 && errno == EINTR);
    *ppbMsg = pThis->abMsg;
    return cbMsg > 0 ? (size_t)cbMsg : 0; /* EOF or error */
}


DECLHIDDEN(void) vmiR3TransportShutdown(PVMIR3TRANSPORT pThis, VMIR3CONN hConn)
{
    RT_NOREF(pThis);
    shutdown((int)hConn, SHUT_RDWR);
}


DECLHIDDEN(void) vmiR3TransportClose(VMIR3CONN hConn)
{
    close((int)hConn);
}

