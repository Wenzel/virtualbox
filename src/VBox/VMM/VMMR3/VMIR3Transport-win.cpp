/* $Id$ */
/** @file
 * VMI - VBoxVMI server transport, Windows: a message mode named pipe.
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
#include <iprt/win/windows.h>
#include <sddl.h> /* For ConvertSidToStringSidW. */

#include "VMIInternal.h"
#include <VBox/vmm/vmapi.h>
#include <VBox/err.h>
#include <VBox/log.h>
#include <iprt/assert.h>
#include <iprt/mem.h>
#include <iprt/string.h>
#include <iprt/utf16.h>


/*********************************************************************************************************************************
*   Defined Constants And Macros                                                                                                 *
*********************************************************************************************************************************/
/** What the name of a local pipe starts with. */
#define VMI_PIPE_PREFIX             "\\\\.\\pipe\\"
/** Size of the kernel's buffer per direction, about what a Linux socket has by
 *  default: a send only waits for the client once this much is unread. */
#define VMI_PIPE_BUF_SIZE           _256K


/*********************************************************************************************************************************
*   Structures and Typedefs                                                                                                      *
*********************************************************************************************************************************/
/** A token's user. */
typedef union VMIR3TOKENUSER
{
    TOKEN_USER      User;
    uint8_t         abPadding[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
} VMIR3TOKENUSER;


/**
 * A pipe instance: waits for a client to connect, then is the connection to it.
 */
typedef struct VMIR3PIPE
{
    /** The transport instance. */
    PVMIR3TRANSPORT pTransport;
    /** The server end. */
    HANDLE          hPipe;
    /** For connecting, then for reading. */
    OVERLAPPED      OvIn;
    /** Set while OvIn is in use, i.e. started and its result not consumed. */
    bool            fInStarted;
    /** Why OvIn failed to start, ERROR_SUCCESS if the I/O manager took it. */
    DWORD           dwInErr;
    /** For writing. */
    OVERLAPPED      OvOut;
    /** The message being received. */
    uint8_t         abIn[VMI_MSG_SIZE_MAX];
    /** The message being sent. */
    uint8_t         abOut[VMI_MSG_SIZE_MAX];
} VMIR3PIPE;
/** Pointer to a pipe instance. */
typedef VMIR3PIPE *PVMIR3PIPE;


/**
 * The transport instance, Windows.  A connection is a PVMIR3PIPE.
 */
typedef struct VMIR3TRANSPORT
{
    /** The pipe's name. */
    PRTUTF16        pwszName;
    /** Our user. */
    VMIR3TOKENUSER  Self;
    /** The pipe's security descriptor (LocalFree). */
    PSECURITY_DESCRIPTOR pSecDesc;
    /** The spare instance, waiting for the next client.  There always is one, so
     *  the name stays ours. */
    PVMIR3PIPE      pListen;
    /** Manual reset event for waking the server on an event or termination. */
    HANDLE          hEvtWakeup;
    /** Manual reset event ending a blocked send, see vmiR3TransportShutdown. */
    HANDLE          hEvtShutdown;
} VMIR3TRANSPORT;


/**
 * Notes how starting an I/O with VMIR3PIPE::OvIn went.
 *
 * @param   pPipe   The pipe instance.
 * @param   fRc     What the Win32 API returned, last error valid.
 */
static void vmiR3PipeInStarted(PVMIR3PIPE pPipe, BOOL fRc)
{
    DWORD const dwErr = fRc ? ERROR_SUCCESS : GetLastError();
    pPipe->fInStarted = true;
    pPipe->dwInErr    = dwErr == ERROR_IO_PENDING ? ERROR_SUCCESS : dwErr;
    if (pPipe->dwInErr != ERROR_SUCCESS)
        SetEvent(pPipe->OvIn.hEvent); /* Not signalled by an I/O that fails right away. */
}


/**
 * Gets the result of the I/O using VMIR3PIPE::OvIn, waiting for it to finish.
 *
 * @returns Win32 status code.
 * @param   pPipe   The pipe instance.
 * @param   pcb     Where to return the number of bytes transferred.
 */
static DWORD vmiR3PipeInResult(PVMIR3PIPE pPipe, DWORD *pcb)
{
    *pcb = 0;
    if (pPipe->dwInErr != ERROR_SUCCESS)
        return pPipe->dwInErr;
    return GetOverlappedResult(pPipe->hPipe, &pPipe->OvIn, pcb, TRUE /*bWait*/) ? ERROR_SUCCESS : GetLastError();
}


/**
 * Closes a pipe instance and frees it.  Bytes already sent stay readable for the
 * client, which DisconnectNamedPipe would discard.
 */
static void vmiR3PipeDestroy(PVMIR3PIPE pPipe)
{
    if (pPipe->hPipe != INVALID_HANDLE_VALUE)
    {
        if (pPipe->fInStarted)
        {
            /* The I/O manager writes to the structure until the I/O is over. */
            CancelIoEx(pPipe->hPipe, &pPipe->OvIn);
            DWORD cbIgnored;
            vmiR3PipeInResult(pPipe, &cbIgnored);
        }
        CloseHandle(pPipe->hPipe);
    }
    if (pPipe->OvIn.hEvent)
        CloseHandle(pPipe->OvIn.hEvent);
    if (pPipe->OvOut.hEvent)
        CloseHandle(pPipe->OvOut.hEvent);
    RTMemFree(pPipe);
}


/**
 * Creates a pipe instance and starts waiting for a client on it.
 *
 * @returns Win32 status code.
 * @param   pThis   The transport instance.
 * @param   fFirst  Set if it must be the first one with this name.
 * @param   ppPipe  Where to return the pipe instance.
 */
static DWORD vmiR3PipeCreate(PVMIR3TRANSPORT pThis, bool fFirst, PVMIR3PIPE *ppPipe)
{
    PVMIR3PIPE const pPipe = (PVMIR3PIPE)RTMemAllocZ(sizeof(*pPipe));
    if (!pPipe)
        return ERROR_NOT_ENOUGH_MEMORY;
    pPipe->pTransport = pThis;
    pPipe->hPipe      = INVALID_HANDLE_VALUE;

    DWORD dwErr = ERROR_SUCCESS;
    pPipe->OvIn.hEvent = CreateEventW(NULL, TRUE /*bManualReset*/, FALSE /*bInitialState*/, NULL);
    if (pPipe->OvIn.hEvent)
        pPipe->OvOut.hEvent = CreateEventW(NULL, TRUE /*bManualReset*/, FALSE /*bInitialState*/, NULL);
    if (!pPipe->OvOut.hEvent)
        dwErr = GetLastError();
    else
    {
        SECURITY_ATTRIBUTES SecAttrs;
        SecAttrs.nLength              = sizeof(SecAttrs);
        SecAttrs.lpSecurityDescriptor = pThis->pSecDesc;
        SecAttrs.bInheritHandle       = FALSE;
        pPipe->hPipe = CreateNamedPipeW(pThis->pwszName,
                                        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (fFirst ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                                        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                        PIPE_UNLIMITED_INSTANCES, VMI_PIPE_BUF_SIZE, VMI_PIPE_BUF_SIZE,
                                        0 /*nDefaultTimeOut*/, &SecAttrs);
        if (pPipe->hPipe != INVALID_HANDLE_VALUE)
        {
            vmiR3PipeInStarted(pPipe, ConnectNamedPipe(pPipe->hPipe, &pPipe->OvIn));
            *ppPipe = pPipe;
            return ERROR_SUCCESS;
        }
        dwErr = GetLastError();
    }
    vmiR3PipeDestroy(pPipe);
    return dwErr;
}


/**
 * Gets a token's user.
 *
 * @returns Win32 status code.
 * @param   hToken  The token, closed in any case.
 * @param   pUser   Where to return the user.
 */
static DWORD vmiR3QueryTokenUser(HANDLE hToken, VMIR3TOKENUSER *pUser)
{
    DWORD cbIgnored = 0;
    DWORD const dwErr = GetTokenInformation(hToken, TokenUser, pUser, sizeof(*pUser), &cbIgnored)
                      ? ERROR_SUCCESS : GetLastError();
    CloseHandle(hToken);
    return dwErr;
}


/**
 * Gets our user and the security descriptor giving it, and nobody else, access
 * to the pipe.
 *
 * The owner is set explicitly, clients check it: for an elevated process it
 * would be the Administrators group by default.
 *
 * @returns Win32 status code.
 * @param   pThis   The transport instance.
 */
static DWORD vmiR3InitSecurity(PVMIR3TRANSPORT pThis)
{
    HANDLE hToken;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken))
        return GetLastError();
    DWORD dwErr = vmiR3QueryTokenUser(hToken, &pThis->Self);
    if (dwErr != ERROR_SUCCESS)
        return dwErr;

    LPWSTR pwszSid = NULL;
    if (!ConvertSidToStringSidW(pThis->Self.User.User.Sid, &pwszSid))
        return GetLastError();
    char szSecDesc[512]; /* A SID string has less than 200 characters. */
    RTStrPrintf(szSecDesc, sizeof(szSecDesc), "O:%lsD:P(A;;GRGW;;;%ls)", pwszSid, pwszSid);
    LocalFree(pwszSid);
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(szSecDesc, SDDL_REVISION_1, &pThis->pSecDesc, NULL))
        return GetLastError();
    return ERROR_SUCCESS;
}


/**
 * Checks that a client runs as our user.
 *
 * Impersonation gives the user that opened the pipe, unlike looking at the
 * process with the client's PID, which may have been reused.
 *
 * @returns VINF_SUCCESS or VERR_ACCESS_DENIED (logged).
 * @param   pThis       The transport instance.
 * @param   hPipe       The pipe instance.
 * @param   idProcess   The client's PID, for logging.
 */
static int vmiR3PipeCheckPeer(PVMIR3TRANSPORT pThis, HANDLE hPipe, ULONG idProcess)
{
    DWORD dwErr = ERROR_SUCCESS;
    HANDLE hToken = NULL;
    if (!ImpersonateNamedPipeClient(hPipe))
        dwErr = GetLastError();
    else
    {
        if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE /*OpenAsSelf*/, &hToken))
            dwErr = GetLastError();
        BOOL const fReverted = RevertToSelf();
        AssertReleaseMsg(fReverted, ("%u\n", GetLastError())); /* Never go on as someone else. */
    }
    VMIR3TOKENUSER Peer;
    RT_ZERO(Peer);
    if (dwErr == ERROR_SUCCESS)
        dwErr = vmiR3QueryTokenUser(hToken, &Peer);
    if (dwErr != ERROR_SUCCESS)
    {
        /* E.g. a client that opened the pipe without SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION. */
        LogRelMax(32, ("VMI: Refused client pid %u: cannot get its user (error %u)\n", idProcess, dwErr));
        return VERR_ACCESS_DENIED;
    }
    if (!EqualSid(Peer.User.User.Sid, pThis->Self.User.User.Sid))
    {
        LogRelMax(32, ("VMI: Refused client pid %u: it runs as another user\n", idProcess));
        return VERR_ACCESS_DENIED;
    }
    return VINF_SUCCESS;
}


DECLHIDDEN(int) vmiR3TransportCreate(PUVM pUVM, const char *pszPath, PVMIR3TRANSPORT *ppTransport)
{
    if (!RTStrIStartsWith(pszPath, VMI_PIPE_PREFIX))
        return VMR3SetError(pUVM, VERR_INVALID_NAME, RT_SRC_POS,
                            "VMI: The pipe name \"%s\" does not start with \"" VMI_PIPE_PREFIX "\"", pszPath);

    PVMIR3TRANSPORT pThis = (PVMIR3TRANSPORT)RTMemAllocZ(sizeof(*pThis));
    if (!pThis)
        return VERR_NO_MEMORY;

    int rc = RTStrToUtf16(pszPath, &pThis->pwszName);
    if (RT_SUCCESS(rc))
    {
        DWORD dwErr = vmiR3InitSecurity(pThis);
        if (dwErr == ERROR_SUCCESS)
        {
            pThis->hEvtWakeup = CreateEventW(NULL, TRUE /*bManualReset*/, FALSE /*bInitialState*/, NULL);
            if (pThis->hEvtWakeup)
                pThis->hEvtShutdown = CreateEventW(NULL, TRUE /*bManualReset*/, FALSE /*bInitialState*/, NULL);
            if (!pThis->hEvtShutdown)
                dwErr = GetLastError();
        }
        if (dwErr == ERROR_SUCCESS)
        {
            dwErr = vmiR3PipeCreate(pThis, true /*fFirst*/, &pThis->pListen);
            if (dwErr == ERROR_SUCCESS)
            {
                *ppTransport = pThis;
                return VINF_SUCCESS;
            }
        }
        if (dwErr == ERROR_ACCESS_DENIED) /* What FILE_FLAG_FIRST_PIPE_INSTANCE fails with. */
            rc = VMR3SetError(pUVM, VERR_RESOURCE_IN_USE, RT_SRC_POS,
                              "VMI: The pipe \"%s\" is in use by another process (another VM with the same VMI/SocketPath?)",
                              pszPath);
        else
            rc = VMR3SetError(pUVM, RTErrConvertFromWin32(dwErr), RT_SRC_POS,
                              "VMI: Failed to create the pipe \"%s\" (error %u)", pszPath, dwErr);
    }
    vmiR3TransportDestroy(pThis);
    return rc;
}


DECLHIDDEN(void) vmiR3TransportDestroy(PVMIR3TRANSPORT pThis)
{
    if (pThis->pListen)
        vmiR3PipeDestroy(pThis->pListen);
    if (pThis->hEvtWakeup)
        CloseHandle(pThis->hEvtWakeup);
    if (pThis->hEvtShutdown)
        CloseHandle(pThis->hEvtShutdown);
    LocalFree(pThis->pSecDesc);
    RTUtf16Free(pThis->pwszName);
    RTMemFree(pThis);
}


DECLHIDDEN(void) vmiR3TransportWakeup(PVMIR3TRANSPORT pThis)
{
    if (!SetEvent(pThis->hEvtWakeup))
        LogRel(("VMI: Cannot wake the server thread up: error %u\n", GetLastError()));
}


DECLHIDDEN(int) vmiR3TransportWait(PVMIR3TRANSPORT pThis, VMIR3CONN hClient, bool fAccept, int cMsTimeout, uint32_t *pfEvents)
{
    *pfEvents = 0;

    HANDLE   ahEvts[3];
    uint32_t afEvts[3];
    DWORD    cEvts = 0;
    ahEvts[cEvts]   = pThis->hEvtWakeup;
    afEvts[cEvts++] = VMIR3TRANSPORT_EVT_WAKEUP;
    if (hClient != NIL_VMIR3CONN)
    {
        /* A pending read is what notices that the client is gone. */
        PVMIR3PIPE const pPipe = (PVMIR3PIPE)hClient;
        if (!pPipe->fInStarted)
            vmiR3PipeInStarted(pPipe, ReadFile(pPipe->hPipe, pPipe->abIn, sizeof(pPipe->abIn), NULL, &pPipe->OvIn));
        ahEvts[cEvts]   = pPipe->OvIn.hEvent;
        afEvts[cEvts++] = VMIR3TRANSPORT_EVT_CLIENT;
    }
    if (fAccept)
    {
        ahEvts[cEvts]   = pThis->pListen->OvIn.hEvent;
        afEvts[cEvts++] = VMIR3TRANSPORT_EVT_ACCEPT;
    }

    if (WaitForMultipleObjects(cEvts, ahEvts, FALSE /*bWaitAll*/, cMsTimeout < 0 ? INFINITE : (DWORD)cMsTimeout) == WAIT_FAILED)
    {
        DWORD const dwErr = GetLastError();
        LogRel(("VMI: WaitForMultipleObjects failed: error %u, server stopped\n", dwErr));
        return RTErrConvertFromWin32(dwErr);
    }

    /* Return everything that is ready, or a busy client would keep others from being accepted. */
    for (DWORD i = 0; i < cEvts; i++)
        if (WaitForSingleObject(ahEvts[i], 0) == WAIT_OBJECT_0)
            *pfEvents |= afEvts[i];
    if (*pfEvents & VMIR3TRANSPORT_EVT_WAKEUP)
        ResetEvent(pThis->hEvtWakeup);
    return VINF_SUCCESS;
}


DECLHIDDEN(int) vmiR3TransportAccept(PVMIR3TRANSPORT pThis, PVMIR3CONN phConn, uint32_t *pidProcess, int *prcPeer)
{
    PVMIR3PIPE const pPipe = pThis->pListen;
    DWORD cbIgnored;
    DWORD dwErr = vmiR3PipeInResult(pPipe, &cbIgnored);
    if (dwErr != ERROR_SUCCESS && dwErr != ERROR_PIPE_CONNECTED /* before ConnectNamedPipe */)
    {
        /* ERROR_NO_DATA: the client is gone already.  Wait for the next one. */
        LogRelMax(32, ("VMI: ConnectNamedPipe failed: error %u\n", dwErr));
        DisconnectNamedPipe(pPipe->hPipe);
        vmiR3PipeInStarted(pPipe, ConnectNamedPipe(pPipe->hPipe, &pPipe->OvIn));
        return dwErr == ERROR_NO_DATA ? VERR_BROKEN_PIPE : VERR_OUT_OF_RESOURCES;
    }

    /* The next spare instance first: without one the client stays pending. */
    PVMIR3PIPE pSpare;
    dwErr = vmiR3PipeCreate(pThis, false /*fFirst*/, &pSpare);
    if (dwErr != ERROR_SUCCESS)
    {
        LogRelMax(32, ("VMI: Cannot create another pipe instance: error %u\n", dwErr));
        return VERR_OUT_OF_RESOURCES;
    }
    pThis->pListen    = pSpare;
    pPipe->fInStarted = false;

    ULONG idProcess = 0;
    GetNamedPipeClientProcessId(pPipe->hPipe, &idProcess);
    *prcPeer    = vmiR3PipeCheckPeer(pThis, pPipe->hPipe, idProcess);
    *pidProcess = idProcess;
    *phConn     = (VMIR3CONN)pPipe;
    return VINF_SUCCESS;
}


DECLHIDDEN(int) vmiR3TransportSend(VMIR3CONN hConn, VMIMSGHDR const *pHdr, void const *pvBody, size_t cbBody)
{
    PVMIR3PIPE const pPipe = (PVMIR3PIPE)hConn;

    /* One write is one message and there is no gathering write for pipes. */
    memcpy(pPipe->abOut, pHdr, sizeof(*pHdr));
    if (cbBody)
        memcpy(&pPipe->abOut[sizeof(*pHdr)], pvBody, cbBody);

    /* It completes right away unless the client left too much unread. */
    DWORD dwWait = WAIT_OBJECT_0;
    if (!WriteFile(pPipe->hPipe, pPipe->abOut, pHdr->cbMsg, NULL, &pPipe->OvOut))
    {
        DWORD const dwErr = GetLastError();
        if (dwErr != ERROR_IO_PENDING)
            return RTErrConvertFromWin32(dwErr);
        HANDLE const ahEvts[2] = { pPipe->OvOut.hEvent, pPipe->pTransport->hEvtShutdown };
        dwWait = WaitForMultipleObjects(RT_ELEMENTS(ahEvts), ahEvts, FALSE /*bWaitAll*/, VMI_SEND_TIMEOUT_MS);
        if (dwWait != WAIT_OBJECT_0)
            CancelIoEx(pPipe->hPipe, &pPipe->OvOut);
    }

    DWORD cbSent = 0;
    if (GetOverlappedResult(pPipe->hPipe, &pPipe->OvOut, &cbSent, TRUE /*bWait*/))
        return cbSent == pHdr->cbMsg ? VINF_SUCCESS : VERR_NET_PROTOCOL_ERROR;
    DWORD const dwErr = GetLastError();
    if (dwErr == ERROR_OPERATION_ABORTED && dwWait == WAIT_TIMEOUT)
    {
        LogRel(("VMI: The client doesn't read its replies\n"));
        return VERR_TIMEOUT;
    }
    return RTErrConvertFromWin32(dwErr);
}


DECLHIDDEN(size_t) vmiR3TransportRecv(PVMIR3TRANSPORT pThis, VMIR3CONN hConn, uint8_t const **ppbMsg)
{
    RT_NOREF(pThis);
    PVMIR3PIPE const pPipe = (PVMIR3PIPE)hConn;
    DWORD cbMsg;
    DWORD const dwErr = vmiR3PipeInResult(pPipe, &cbMsg);
    pPipe->fInStarted = false;
    *ppbMsg = pPipe->abIn;
    if (dwErr == ERROR_MORE_DATA)
        return VMI_MSG_SIZE_MAX + 1; /* The real size does not matter. */
    return dwErr == ERROR_SUCCESS ? cbMsg : 0;
}


DECLHIDDEN(void) vmiR3TransportShutdown(PVMIR3TRANSPORT pThis, VMIR3CONN hConn)
{
    /* Receiving never blocks: vmiR3TransportWait does the waiting. */
    RT_NOREF(hConn);
    SetEvent(pThis->hEvtShutdown);
}


DECLHIDDEN(void) vmiR3TransportClose(VMIR3CONN hConn)
{
    vmiR3PipeDestroy((PVMIR3PIPE)hConn);
}

