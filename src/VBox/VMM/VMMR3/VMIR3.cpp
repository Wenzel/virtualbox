/* $Id$ */
/** @file
 * VMI - VBoxVMI, the virtual machine introspection server.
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

/** @page pg_vmi    VMI - VBoxVMI Server
 *
 * Serves the VBoxVMI protocol to one introspection client at a time over a
 * per-VM Unix domain socket (SOCK_SEQPACKET).  It is off unless the VM config
 * has VMI/Enabled (extradata VBoxInternal/VMI/Enabled), and is started at VM
 * creation like the TCP debugger console.  One thread, owned by this module,
 * accepts connections and serves the connected client.
 *
 * See doc/technical/VBoxVMI-protocol.md and doc/technical/VBoxVMI-design.md.
 */


/*********************************************************************************************************************************
*   Header Files                                                                                                                 *
*********************************************************************************************************************************/
#define LOG_GROUP LOG_GROUP_VM
#define VMCPU_INCL_CPUM_GST_CTX /* The register commands access the guest context directly. */
#include <VBox/vmm/vmi.h>
#include <VBox/vmm/cfgm.h>
#include <VBox/vmm/cpum.h>
#include <VBox/vmm/em.h>
#include <VBox/vmm/hm.h>
#include <VBox/vmm/iem.h>
#include <VBox/vmm/mm.h>
#include <VBox/vmm/pgm.h>
#include <VBox/vmm/vmm.h>
#include "PGMInternal.h"
#include "DBGFInternal.h"
#include "HMInternal.h"
#include "VMInternal.h"
#include <VBox/vmm/vm.h>
#include <VBox/vmm/trpm.h>
#include <VBox/vmm/uvm.h>
#include <VBox/err.h>
#include <VBox/log.h>
#include <VBox/sup.h>
#include <iprt/asm.h>
#include <iprt/assert.h>
#include <iprt/dir.h>
#include <iprt/mem.h>
#include <iprt/path.h>
#include <iprt/semaphore.h>
#include <iprt/string.h>
#include <iprt/thread.h>
#include <iprt/time.h>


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
*   Defined Constants And Macros                                                                                                 *
*********************************************************************************************************************************/
/** A client that doesn't read its replies for this long is dropped. */
#define VMI_SEND_TIMEOUT_MS         5000
/** How long VMIR3Terminate waits for the server thread (longer than a send). */
#define VMI_TERM_TIMEOUT_MS         15000
/** How long the server stops accepting after running out of file descriptors. */
#define VMI_ACCEPT_BACKOFF_MS       1000
/** A client's pause that holds the EMTs this long becomes a VirtualBox suspend. */
#define VMI_HOLD_SUSPEND_MS         100


/*********************************************************************************************************************************
*   Structures and Typedefs                                                                                                      *
*********************************************************************************************************************************/
/**
 * Event state of one vCPU, changed only on that vCPU's EMT.
 */
typedef struct VMIR3CPU
{
    /** Set while the vCPU waits for the reply to its event. */
    bool        fParked;
    /** A page fault was injected while parked; deliver it before the intercepted instruction. */
    bool        fInjectedPf;
    /** Set by the reply: deliver the intercepted #BP to the guest. */
    bool        fReinject;
    /** Set by an emulation reply: the instruction ran, see rcEmulated. */
    bool        fEmulated;
    /** The event's kind, VMI_INTERCEPT_XXX. */
    uint32_t    uKind;
    /** Instruction length of the intercepted int3. */
    uint32_t    cbInstr;
    /** CPUID's original RIP and the RIP after its single IEM execution. */
    uint64_t    uCpuidRip;
    uint64_t    uCpuidNextRip;
    /** IEM's status for the instruction an emulation reply ran. */
    int32_t     rcEmulated;
} VMIR3CPU;
/** Pointer to the event state of one vCPU. */
typedef VMIR3CPU *PVMIR3CPU;


/**
 * The VBoxVMI server instance.
 */
typedef struct VMIR3
{
    /** The user mode VM handle. */
    PUVM            pUVM;
    /** The server thread. */
    RTTHREAD        hThread;
    /** The listening socket. */
    int             fdListen;
    /** Set once we bound the socket: only then is the file at pszPath ours. */
    bool            fBound;
    /** Device and inode of our socket file, so teardown never removes someone else's. */
    dev_t           devSock;
    ino_t           inoSock;
    /** The connected client, -1 if none.  Changed by the server thread only,
     *  under hMtxClient so that VMIR3Terminate can shut it down. */
    int             fdClient;
    RTSEMFASTMUTEX  hMtxClient;
    /** Protects the pending events and their occurrence ordering. */
    RTSEMFASTMUTEX  hMtxEvents;
    /** Ring of events not yet sent, at most one per vCPU, so cCpus entries. */
    VMIEVENT       *paEvents;
    /** Ring index of the oldest pending event. */
    uint32_t        iEventRead;
    /** Ring index of the next event. */
    uint32_t        iEventWrite;
    /** Number of pending events. */
    uint32_t        cEvents;
    /** Set by VMIR3Reset: send VMI_MSG_VM_RESET instead of events and end the session. */
    bool            fReset;
    /** Per-vCPU event state, cCpus entries. */
    PVMIR3CPU       paCpus;
    /** Allocation state of the startup-reserved Hidden pages. */
    uint8_t        *pbHiddenAllocated;
    /** Distinguishes an event wakeup from termination on the same pipe. */
    bool volatile   fTerminating;
    /** Pipe for waking the server on an event or termination: [0] read, [1] write. */
    int             afdWakeup[2];
    /** Set when the client completed the handshake. */
    bool volatile   fHandshaked;
    /** Set when a VMI_MSG_PAUSE of the connected client suspended the VM (not
     *  one that found it suspended already).  Cleared by the client's
     *  VMI_MSG_RESUME and when the session ends.  The VM is still suspended by
     *  that pause only while cResumes equals cResumesAtPause, see
     *  vmiR3IsPausedByClient. */
    bool            fPausedByClient;
    /** cResumes read before the client's pause suspended the VM. */
    uint32_t        cResumesAtPause;
    /** Number of resumes (VMSTATE_RESUMING) by anyone, counted by vmiR3AtState
     *  on an EMT. */
    uint32_t volatile cResumes;
    /** Set while the client's pause holds every EMT out of guest code without
     *  suspending the VM, see vmiR3Hold.  Changed by the server thread only. */
    bool volatile   fHold;
    /** Number of the current hold: a late request of an earlier one does nothing. */
    uint32_t volatile uHoldGen;
    /** Number of EMTs holding for the current hold. */
    uint32_t volatile cHeld;
    /** Signalled by each EMT starting to hold. */
    RTSEMEVENT      hEvtHeld;
    /** RTTimeMilliTS when the current hold started or was last checked for a suspend. */
    uint64_t        msHoldStart;
    /** Set while vmiR3AtState is registered. */
    bool            fAtStateRegistered;
    /** RTTimeMilliTS until which accepting is suspended (out of descriptors). */
    uint64_t        msAcceptResume;
    /** The socket path (heap). */
    char           *pszPath;
    /** Message buffer, sized so that larger messages are detected (MSG_TRUNC). */
    uint8_t         abMsg[VMI_MSG_SIZE_MAX];
    /** Reply body buffer. */
    uint8_t         abReply[VMI_MSG_SIZE_MAX - sizeof(VMIMSGHDR)];
} VMIR3;
/** Pointer to the VBoxVMI server instance. */
typedef VMIR3 *PVMIR3;


/**
 * Sends a message to a socket.
 *
 * @returns VBox status code, VERR_TIMEOUT if the peer doesn't read.
 * @param   fd          The socket.
 * @param   idReq       The request ID (zero if not a reply).
 * @param   uType       The message type.
 * @param   fFlags      The message flags.
 * @param   rcMsg       The status code to put in the header.
 * @param   pvBody      The body.
 * @param   cbBody      The size of the body.
 */
static int vmiR3Send(int fd, uint32_t idReq, uint16_t uType, uint16_t fFlags, int32_t rcMsg, void const *pvBody, size_t cbBody)
{
    AssertReturn(cbBody <= VMI_MSG_SIZE_MAX - sizeof(VMIMSGHDR), VERR_BUFFER_OVERFLOW);
    VMIMSGHDR Hdr;
    Hdr.cbMsg  = (uint32_t)(sizeof(Hdr) + cbBody);
    Hdr.idReq  = idReq;
    Hdr.uType  = uType;
    Hdr.fFlags = fFlags;
    Hdr.rc     = rcMsg;

    /* Header and body as one record, without copying them together. */
    struct iovec aIov[2];
    aIov[0].iov_base = &Hdr;
    aIov[0].iov_len  = sizeof(Hdr);
    aIov[1].iov_base = (void *)pvBody;
    aIov[1].iov_len  = cbBody;
    struct msghdr Msg;
    RT_ZERO(Msg);
    Msg.msg_iov    = aIov;
    Msg.msg_iovlen = RT_ELEMENTS(aIov);

    ssize_t cbSent;
    do
        cbSent = sendmsg(fd, &Msg, MSG_NOSIGNAL);
    while (cbSent < 0 && errno == EINTR);
    if (cbSent == (ssize_t)Hdr.cbMsg)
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


/**
 * Sends a VMI_MSG_HELLO message carrying our magic, version and hidden page pool size.
 */
static int vmiR3SendHello(PVMIR3 pThis, uint32_t idReq, uint16_t fFlags, int32_t rcMsg)
{
    VMIHELLO Hello;
    Hello.u32Magic        = VMI_MAGIC;
    Hello.u32Version      = VMI_VERSION;
    Hello.cVmiHiddenPages = pThis->pUVM && pThis->pUVM->pVM ? pThis->pUVM->pVM->pgm.s.cVmiHiddenPages : 0;
    Hello.u32Reserved     = 0;
    return vmiR3Send(pThis->fdClient, idReq, VMI_MSG_HELLO, fFlags, rcMsg, &Hello, sizeof(Hello));
}


/**
 * @callback_method_impl{FNVMATSTATE, Counts the resumes.}
 *
 * Runs on the EMT changing the state.  The only way from Suspended back to
 * running is Resuming (a reset of a suspended VM leaves it suspended).
 */
static DECLCALLBACK(void) vmiR3AtState(PUVM pUVM, PCVMMR3VTABLE pVMM, VMSTATE enmState, VMSTATE enmOldState, void *pvUser)
{
    RT_NOREF(pUVM, pVMM, enmOldState);
    if (enmState == VMSTATE_RESUMING)
        ASMAtomicIncU32(&((PVMIR3)pvUser)->cResumes);
}


/**
 * Whether the VM is still suspended by the connected client's pause: the
 * client's pause suspended it and nobody resumed it since, even if someone
 * paused it again.
 */
static bool vmiR3IsPausedByClient(PVMIR3 pThis)
{
    return pThis->fPausedByClient
        && ASMAtomicReadU32(&pThis->cResumes) == pThis->cResumesAtPause;
}


/**
 * State captured for the disconnect's conditional resume.
 */
typedef struct VMIR3RESUMECHECK
{
    /** The session being cleaned up. */
    PVMIR3     pThis;
    /** The resume generation owned by its pause. */
    uint32_t   cResumesAtPause;
} VMIR3RESUMECHECK;


/**
 * Verifies pause ownership on the first EMT in VMR3ResumeIf's rendezvous.
 *
 * No other suspend or resume rendezvous can interleave between this check and
 * the transition to Resuming.
 */
static DECLCALLBACK(int) vmiR3ResumeCheckOnEmt(PUVM pUVM, void *pvUser)
{
    VMIR3RESUMECHECK const *pCheck = (VMIR3RESUMECHECK const *)pvUser;
    PVMIR3 const pThis = pCheck->pThis;
    if (   pThis->fPausedByClient
        && pThis->cResumesAtPause == pCheck->cResumesAtPause
        && ASMAtomicReadU32(&pThis->cResumes) == pCheck->cResumesAtPause
        && VMR3GetStateU(pUVM) == VMSTATE_SUSPENDED
        && VMR3GetSuspendReason(pUVM) == VMSUSPENDREASON_USER
        && !VMR3TeleportedAndNotFullyResumedYet(pUVM->pVM))
        return VINF_SUCCESS;
    return VERR_CANCELLED;
}

/**
 * Serves the calling EMT's requests and VM-wide rendezvous once, or waits for
 * one, while the EMT stays out of guest code: parked at its event or held by
 * the client's pause.
 *
 * @returns VINF_SUCCESS to go on waiting, or the status ending the wait:
 *          VINF_EM_RESET, VINF_EM_OFF, VINF_EM_TERMINATE or a failure.
 * @param   pVM     The cross context VM structure.
 * @param   pVCpu   The cross context virtual CPU structure of the calling EMT.
 */
static int vmiR3ServeEmt(PVM pVM, PVMCPU pVCpu)
{
    int rc;
    if (VM_FF_IS_SET(pVM, VM_FF_EMT_RENDEZVOUS))
        rc = VMMR3EmtRendezvousFF(pVM, pVCpu);
    else if (VM_FF_IS_SET(pVM, VM_FF_REQUEST) || VMCPU_FF_IS_SET(pVCpu, VMCPU_FF_REQUEST))
    {
        rc = VMR3ReqProcessU(pVM->pUVM, VMCPUID_ANY, false /*fPriorityOnly*/);
        if (rc == VINF_SUCCESS)
            rc = VMR3ReqProcessU(pVM->pUVM, pVCpu->idCpu, false /*fPriorityOnly*/);
    }
    else if (VMR3GetState(pVM) >= VMSTATE_POWERING_OFF)
        rc = VINF_EM_OFF;
    else
        rc = VMR3WaitU(pVCpu->pUVCpu);
    if (   rc == VINF_EM_RESET
        || rc == VINF_EM_OFF
        || rc == VINF_EM_TERMINATE
        || RT_FAILURE(rc))
        return rc;
    return VINF_SUCCESS;
}


/**
 * Holds the calling EMT out of guest code until the client's pause ends.
 *
 * Queued to every EMT by vmiR3Hold.  The EMT serves its requests and VM-wide
 * rendezvous like a parked one meanwhile, so VBoxVMI commands and VirtualBox's
 * own suspend, resume and power off work.  The statuses those return are
 * dropped like when parked: the VM state tells EM what to do afterwards.
 *
 * @returns VINF_EM_SUSPEND if the VM was suspended meanwhile, the status that
 *          ended the hold early (see vmiR3ServeEmt), or VINF_SUCCESS.
 * @param   pVM     The cross context VM structure.
 * @param   pThis   The VBoxVMI server instance.
 * @param   uGen    The hold this request is for.
 */
static DECLCALLBACK(int) vmiR3HoldOnEmt(PVM pVM, PVMIR3 pThis, uint32_t uGen)
{
    if (!ASMAtomicReadBool(&pThis->fHold) || ASMAtomicReadU32(&pThis->uHoldGen) != uGen)
        return VINF_SUCCESS; /* A hold that failed to start. */
    ASMAtomicIncU32(&pThis->cHeld);
    RTSemEventSignal(pThis->hEvtHeld);
    PVMCPU const pVCpu = VMMGetCpu(pVM);
    while (ASMAtomicReadBool(&pThis->fHold))
    {
        int const rc = vmiR3ServeEmt(pVM, pVCpu);
        if (rc != VINF_SUCCESS)
            return rc;
    }
    switch (VMR3GetState(pVM))
    {
        case VMSTATE_SUSPENDED:
        case VMSTATE_SUSPENDED_LS:
        case VMSTATE_SUSPENDED_EXT_LS:
            return VINF_EM_SUSPEND;
        default:
            return VINF_SUCCESS;
    }
}


/** Wakes a held EMT from VMR3WaitU, which returns on a request only. */
static DECLCALLBACK(int) vmiR3WakeOnEmt(void)
{
    return VINF_SUCCESS;
}


/**
 * Ends the client's hold: the EMTs go back to guest code.
 */
static void vmiR3Unhold(PVMIR3 pThis)
{
    ASMAtomicWriteBool(&pThis->fHold, false);
    for (VMCPUID idCpu = 0; idCpu < pThis->pUVM->cCpus; idCpu++)
    {
        int rc = VMR3ReqCallNoWaitU(pThis->pUVM, idCpu, (PFNRT)vmiR3WakeOnEmt, 0);
        if (RT_FAILURE(rc))
            LogRel(("VMI: Cannot wake vCPU %u after a pause: %Rrc\n", idCpu, rc));
    }
}


/**
 * Pauses the running VM for the client by holding every EMT out of guest code,
 * without VirtualBox's suspend: that suspends the devices too and costs about
 * 10 ms per pause, so a pause per DRAKVUF trap made the guest crawl.  The
 * server thread turns a hold that lasts into a suspend, see vmiR3HoldToSuspend.
 *
 * @returns VBox status code; VINF_SUCCESS once every EMT holds.
 */
static int vmiR3Hold(PVMIR3 pThis)
{
    PUVM const pUVM = pThis->pUVM;
    uint32_t const uGen = ASMAtomicIncU32(&pThis->uHoldGen);
    ASMAtomicWriteU32(&pThis->cHeld, 0);
    ASMAtomicWriteBool(&pThis->fHold, true);
    int rc = VINF_SUCCESS;
    for (VMCPUID idCpu = 0; idCpu < pUVM->cCpus && RT_SUCCESS(rc); idCpu++)
        rc = VMR3ReqCallNoWaitU(pUVM, idCpu, (PFNRT)vmiR3HoldOnEmt, 3, pUVM->pVM, pThis, uGen);
    while (RT_SUCCESS(rc) && ASMAtomicReadU32(&pThis->cHeld) < pUVM->cCpus)
    {
        if (VMR3GetStateU(pUVM) >= VMSTATE_POWERING_OFF)
            rc = VERR_VM_INVALID_VM_STATE;
        else
            RTSemEventWait(pThis->hEvtHeld, 100 /*ms, to check the state*/);
    }
    if (RT_FAILURE(rc))
        vmiR3Unhold(pThis);
    else
        pThis->msHoldStart = RTTimeMilliTS();
    return rc;
}

#ifdef VBOX_VMM_TARGET_X86
/** Finds an MSR write intercept entry; returns the entry count if absent. */
static uint32_t vmiR3FindMsr(PVMCPU pVCpu, uint32_t idMsr)
{
    uint32_t iMsr = 0;
    while (iMsr < pVCpu->hm.s.Vmi.cMsrs && pVCpu->hm.s.Vmi.aMsrs[iMsr].idMsr != idMsr)
        iMsr++;
    return iMsr;
}


/**
 * Whether an intercept is set on the calling EMT's vCPU.
 *
 * @param   pVCpu   The cross context virtual CPU structure of the calling EMT.
 * @param   uKind   The intercept, VMI_INTERCEPT_XXX (validated).
 * @param   uReg    The control register (0, 3, 4) or MSR index; ignored otherwise.
 */
static bool vmiR3IsIntercepted(PVMCPU pVCpu, uint32_t uKind, uint32_t uReg)
{
    switch (uKind)
    {
        case VMI_INTERCEPT_BREAKPOINT:  return pVCpu->dbgf.s.fVmiBreakpoint;
        case VMI_INTERCEPT_SINGLESTEP:  return pVCpu->dbgf.s.fVmiSingleStep;
        case VMI_INTERCEPT_CR_WRITE:    return RT_BOOL(pVCpu->hm.s.Vmi.fCrWrites & RT_BIT_32(uReg));
        /* An unrestricted step lifts it for one instruction only. */
        case VMI_INTERCEPT_PAGE_ACCESS: return pVCpu->pgm.s.Vmi.fIntercept || pVCpu->dbgf.s.fVmiFastStepUnrestricted;
        case VMI_INTERCEPT_CPUID:       return pVCpu->hm.s.Vmi.fCpuidIntercept;
        case VMI_INTERCEPT_DEBUG:       return pVCpu->dbgf.s.fVmiDebug;
        default:
        {
            uint32_t const iMsr = vmiR3FindMsr(pVCpu, uReg);
            return iMsr < pVCpu->hm.s.Vmi.cMsrs && (pVCpu->hm.s.Vmi.aMsrs[iMsr].fFlags & HM_VMI_MSR_F_ACTIVE);
        }
    }
}


/**
 * Changes an intercept on its vCPU's EMT, serialized with debugger attach.
 *
 * CR and MSR write intercepts are VT-x controls of this vCPU (ADR-0006): the
 * HM_CHANGED_XXX flags make ring-0 apply them to the VMCS before the next entry.
 *
 * @returns VBox status code.
 * @param   pVM     The cross context VM structure.
 * @param   uKind   The intercept, VMI_INTERCEPT_XXX (validated).
 * @param   uReg    The control register (0, 3, 4) or MSR index; zero otherwise.
 * @param   fSet    Set or clear.
 */
static DECLCALLBACK(int) vmiR3InterceptOnEmt(PVM pVM, uint32_t uKind, uint32_t uReg, bool fSet)
{
    PVMCPU pVCpu = VMMGetCpu(pVM);
    if (vmiR3IsIntercepted(pVCpu, uKind, uReg) == fSet)
        return VINF_SUCCESS;
    if (fSet && pVM->dbgf.s.fAttached)
        return VERR_DBGF_ALREADY_ATTACHED;
    if (   fSet
        && uKind != VMI_INTERCEPT_BREAKPOINT
        && (   !HMR3IsVmxEnabled(pVM->pUVM)
            || (   uKind == VMI_INTERCEPT_SINGLESTEP
                && !(pVM->hm.s.ForR3.vmx.Msrs.ProcCtls.n.allowed1 & VMX_PROC_CTLS_MONITOR_TRAP_FLAG))
            || (uKind == VMI_INTERCEPT_PAGE_ACCESS && !HMR3IsNestedPagingActive(pVM->pUVM))))
        return VERR_NOT_SUPPORTED;
    switch (uKind)
    {
        case VMI_INTERCEPT_BREAKPOINT:
            pVCpu->dbgf.s.fVmiBreakpoint = fSet;
            if (fSet)
                ASMAtomicIncU32(&pVM->dbgf.s.cVmiBreakpoints);
            else
                ASMAtomicDecU32(&pVM->dbgf.s.cVmiBreakpoints);
            break;
        case VMI_INTERCEPT_SINGLESTEP:
            pVCpu->dbgf.s.fVmiSingleStep = fSet;
            pVCpu->dbgf.s.fSingleSteppingRaw = fSet || pVCpu->dbgf.s.fVmiFastStep;
            if (fSet)
                pVCpu->dbgf.s.fVmiStepped = true;
            break;
        case VMI_INTERCEPT_CR_WRITE:
            pVCpu->hm.s.Vmi.fCrWrites ^= RT_BIT_32(uReg);
            /* The CR0 export also decides CR3-load exiting. */
            ASMAtomicUoOrU64(&pVCpu->hm.s.fCtxChanged, HM_CHANGED_GUEST_CR0 | HM_CHANGED_GUEST_CR4);
            break;
        case VMI_INTERCEPT_CPUID:
            pVCpu->hm.s.Vmi.fCpuidIntercept = fSet;
            break;
        case VMI_INTERCEPT_DEBUG:
            pVCpu->dbgf.s.fVmiDebug = fSet;
            break;
        case VMI_INTERCEPT_PAGE_ACCESS:
            pVCpu->dbgf.s.fVmiFastStepUnrestricted = false;
#ifndef VBOX_WITH_ONLY_PGM_NEM_MODE
        {
            int rc = pgmVmiSwitchEptView(pVCpu, pVCpu->pgm.s.Vmi.idView, fSet);
            if (RT_FAILURE(rc))
                return rc;
            ASMAtomicUoOrU64(&pVCpu->hm.s.fCtxChanged, HM_CHANGED_GUEST_CR3);
            break;
        }
#else
            pVCpu->pgm.s.Vmi.fIntercept = fSet;
            break;
#endif
        default:
        {
            uint32_t const iMsr = vmiR3FindMsr(pVCpu, uReg);
            if (fSet)
            {
                if (iMsr == pVCpu->hm.s.Vmi.cMsrs)
                {
                    /* Entries of cleared intercepts count until ring-0 restored their bitmap bit. */
                    if (iMsr >= RT_ELEMENTS(pVCpu->hm.s.Vmi.aMsrs))
                        return VERR_OUT_OF_RESOURCES;
                    pVCpu->hm.s.Vmi.aMsrs[iMsr].idMsr  = uReg;
                    pVCpu->hm.s.Vmi.aMsrs[iMsr].fFlags = 0;
                    pVCpu->hm.s.Vmi.cMsrs++;
                }
                pVCpu->hm.s.Vmi.aMsrs[iMsr].fFlags |= HM_VMI_MSR_F_ACTIVE;
            }
            else
                pVCpu->hm.s.Vmi.aMsrs[iMsr].fFlags &= ~HM_VMI_MSR_F_ACTIVE; /* Ring-0 restores the bitmap, drops the entry. */
            ASMAtomicUoOrU64(&pVCpu->hm.s.fCtxChanged, HM_CHANGED_GUEST_OTHER_MSRS);
            break;
        }
    }
    if (fSet)
        ASMAtomicIncU32(&pVM->dbgf.s.cVmiIntercepts);
    else
        ASMAtomicDecU32(&pVM->dbgf.s.cVmiIntercepts);
    return VINF_SUCCESS;
}


/**
 * A VMI_MSG_PAGE_ACCESS_SET request for vmiR3PageAccessSetRendezvous, or the
 * removal of every restriction (GCPhys NIL_RTGCPHYS).
 */
typedef struct VMIR3PAGEACCESSSET
{
    uint16_t    idView;
    RTGCPHYS    GCPhys;
    /** The allowed VMI_PAGE_ACCESS_XXX. */
    uint32_t    fAllowed;
    /** The result. */
    int         rc;
} VMIR3PAGEACCESSSET;


/**
 * Looks up the RAM page of a page access request, PGM lock held.
 *
 * @returns VBox status code: VERR_PGM_INVALID_GC_PHYSICAL_ADDRESS without
 *          memory, VERR_PGM_PHYS_PAGE_RESERVED for MMIO, MMIO2 and ROM.
 */
static int vmiR3PageAccessLookup(PVM pVM, RTGCPHYS GCPhys, PPGMPAGE *ppPage)
{
    *ppPage = pgmPhysGetPageSlow(pVM, GCPhys);
    if (!*ppPage)
        return VERR_PGM_INVALID_GC_PHYSICAL_ADDRESS;
    if (PGM_PAGE_GET_TYPE(*ppPage) != PGMPAGETYPE_RAM)
        return VERR_PGM_PHYS_PAGE_RESERVED;
    return VINF_SUCCESS;
}


/** Frees one sparse Memory-view page while destroying the tree. */
static DECLCALLBACK(int) vmiR3FreeViewPage(PAVLGCPHYSNODECORE pNode, void *pvUser)
{
    RT_NOREF(pvUser);
    MMR3HeapFree(pNode);
    return VINF_SUCCESS;
}

/** Empties the VBoxVMI page hash table, if any (EMT rendezvous, or before it is published). */
static void vmiR3ClearPageHash(PVM pVM)
{
    PPGMVMIPAGEHASH const paHash = pVM->pgm.s.paVmiPageHashR3;
    if (paHash)
        for (uint32_t i = 0; i < PGM_VMI_HASH_TABLE_SIZE; i++)
            paHash[i].GCPhysPage = NIL_RTGCPHYS;
    pVM->pgm.s.cVmiPageHashEntries = 0;
    pVM->pgm.s.fVmiPageHashFull    = false;
}

/** Gets or creates sparse Memory-view state for a RAM page and its ring-0 hash table copy,
 *  PGM lock held, in an EMT rendezvous (ring-0 reads the table unlocked). */
static int vmiR3GetViewPage(PVM pVM, RTGCPHYS GCPhys, bool fCreate, PPGMVMIPAGE *ppVmiPage)
{
    RTGCPHYS const GCPhysPage = GCPhys & ~(RTGCPHYS)GUEST_PAGE_OFFSET_MASK;
    *ppVmiPage = (PPGMVMIPAGE)RTAvlGCPhysGet(&pVM->pgm.s.VmiPages, GCPhysPage);
    if (*ppVmiPage || !fCreate)
        return VINF_SUCCESS;
    *ppVmiPage = (PPGMVMIPAGE)MMR3HeapAllocZ(pVM, MM_TAG_PGM, sizeof(**ppVmiPage));
    if (!*ppVmiPage)
        return VERR_NO_MEMORY;
    (*ppVmiPage)->Core.Key = GCPhysPage;
    for (uint32_t idView = 0; idView < VMI_MEMORY_VIEW_MAX; idView++)
        (*ppVmiPage)->aidRemap[idView] = VMI_REMAP_RESTORE_PAGE;
    if (!RTAvlGCPhysInsert(&pVM->pgm.s.VmiPages, &(*ppVmiPage)->Core))
    {
        MMR3HeapFree(*ppVmiPage);
        return VERR_ALREADY_EXISTS;
    }
    if (pVM->pgm.s.cVmiPageHashEntries >= PGM_VMI_HASH_TABLE_MAX)
        pVM->pgm.s.fVmiPageHashFull = true; /* Ring-0 hands every view miss to ring-3 again. */
    else
    {
        PPGMVMIPAGEHASH pEntry = pgmVmiHashLookup(pVM, GCPhysPage, true /*fCreate*/);
        if (pEntry)
        {
            for (uint32_t idView = 0; idView < VMI_MEMORY_VIEW_MAX; idView++)
                pEntry->aidRemap[idView] = VMI_REMAP_RESTORE_PAGE;
            RT_ZERO(pEntry->afDenied);
            pEntry->GCPhysPage = GCPhysPage;
            pVM->pgm.s.cVmiPageHashEntries++;
        }
    }
    return VINF_SUCCESS;
}

/**
 * Sets a page restriction or removes every session restriction in a rendezvous.
 *
 * The Default view's restriction lives in the per-page PGMPAGE bits (`u3VmiDeniedY`), read and
 * written from every context, same as before Memory views; other views live in the sparse
 * `VmiPages` heap tree, ring-3 only, mirrored into the page hash table that ring-0 reads
 * (`pgmVmiGetPageAccess`, `pgmVmiGetRemap`).
 *
 * ONCE rendezvous: stops all vCPUs to update pool tracking (pgmPoolTrackUpdateGCPhys modifies
 * shadow page tables that running vCPUs might be using). Physical handlers (PGMR3PhysRomProtect)
 * use PGM lock alone, but those are rare initialization-time operations. VMI page access changes
 * happen frequently during introspection; the rendezvous ensures no vCPU is mid-#PF on a page
 * we're changing.
 */
static DECLCALLBACK(VBOXSTRICTRC) vmiR3PageAccessSetRendezvous(PVM pVM, PVMCPU pVCpu, void *pvUser)
{
    VMIR3PAGEACCESSSET *pReq = (VMIR3PAGEACCESSSET *)pvUser;
    PGM_LOCK_VOID(pVM);
    bool fChanged = false;
    bool fFlushTLBs = false;
    bool fDefaultViewSinglePage = false;
    PPGMPAGE pPageForFlush = NULL;
    RTGCPHYS GCPhysForFlush = NIL_RTGCPHYS;
    if (pReq->GCPhys == NIL_RTGCPHYS)
    {
        Assert(pReq->idView == VMI_MEMORY_VIEW_DEFAULT);
        uint32_t const cLookupEntries = RT_MIN(pVM->pgm.s.RamRangeUnion.cLookupEntries, RT_ELEMENTS(pVM->pgm.s.aRamRangeLookup));
        for (uint32_t idxLookup = 0; idxLookup < cLookupEntries; idxLookup++)
        {
            uint32_t const idRamRange = PGMRAMRANGELOOKUPENTRY_GET_ID(pVM->pgm.s.aRamRangeLookup[idxLookup]);
            AssertContinue(idRamRange < RT_ELEMENTS(pVM->pgm.s.apRamRanges));
            PPGMRAMRANGE const pRam = pVM->pgm.s.apRamRanges[idRamRange];
            AssertContinue(pRam);
            for (uint32_t iPage = 0; iPage < (pRam->cb >> GUEST_PAGE_SHIFT); iPage++)
                if (PGM_PAGE_GET_VMI_DENIED(&pRam->aPages[iPage]))
                {
                    PGM_PAGE_SET_VMI_DENIED(&pRam->aPages[iPage], 0);
                    fChanged = true;
                }
        }
        if (pVM->pgm.s.cVmiRestrictedPages)
        {
            ASMAtomicSubU32(&pVM->dbgf.s.cVmiIntercepts, pVM->pgm.s.cVmiRestrictedPages);
            pVM->pgm.s.cVmiRestrictedPages = 0;
        }
        RTAvlGCPhysDestroy(&pVM->pgm.s.VmiPages, vmiR3FreeViewPage, pVM);
        vmiR3ClearPageHash(pVM);
        pReq->rc = VINF_SUCCESS;
    }
    else
    {
        PPGMPAGE pPage;
        pReq->rc = vmiR3PageAccessLookup(pVM, pReq->GCPhys, &pPage);
        uint8_t const fDenied = (uint8_t)(VMI_PAGE_ACCESS_RWX & ~pReq->fAllowed);
        if (RT_SUCCESS(pReq->rc) && fDenied && pVM->dbgf.s.fAttached)
            pReq->rc = VERR_DBGF_ALREADY_ATTACHED;
        else if (RT_SUCCESS(pReq->rc))
        {
            uint8_t fOld;
            PPGMVMIPAGE pVmiPage = NULL;
            if (pReq->idView == VMI_MEMORY_VIEW_DEFAULT)
                fOld = (uint8_t)PGM_PAGE_GET_VMI_DENIED(pPage);
            else
            {
                pReq->rc = vmiR3GetViewPage(pVM, pReq->GCPhys, fDenied != 0, &pVmiPage);
                fOld = RT_SUCCESS(pReq->rc) && pVmiPage ? pVmiPage->afDenied[pReq->idView] : 0;
            }
            if (RT_SUCCESS(pReq->rc) && fOld != fDenied)
            {
                if (!fOld)
                {
                    pVM->pgm.s.cVmiRestrictedPages++;
                    ASMAtomicIncU32(&pVM->dbgf.s.cVmiIntercepts);
                }
                else if (!fDenied)
                {
                    pVM->pgm.s.cVmiRestrictedPages--;
                    ASMAtomicDecU32(&pVM->dbgf.s.cVmiIntercepts);
                }
                if (pReq->idView == VMI_MEMORY_VIEW_DEFAULT)
                {
                    PGM_PAGE_SET_VMI_DENIED(pPage, fDenied);
                    fDefaultViewSinglePage = true;
                    pPageForFlush = pPage;
                    GCPhysForFlush = pReq->GCPhys;
                }
                else
                {
                    pVmiPage->afDenied[pReq->idView] = fDenied;
                    pPageForFlush = pPage;
                    GCPhysForFlush = pReq->GCPhys;
                    PPGMVMIPAGEHASH pEntry = pgmVmiHashLookup(pVM, pVmiPage->Core.Key, false);
                    if (pEntry)
                        pEntry->afDenied[pReq->idView] = fDenied;
                }
                fChanged = true;
            }
        }
    }
    if (fChanged)
    {
        /* Step 1-2: For single-page changes, use targeted flush like physical handlers */
        if (pReq->GCPhys != NIL_RTGCPHYS)
        {
#ifndef VBOX_WITH_ONLY_PGM_NEM_MODE
            int rc2 = pgmPoolTrackUpdateGCPhys(pVM, GCPhysForFlush, pPageForFlush,
                                               true /* fFlushPTEs */, &fFlushTLBs);
            if (RT_FAILURE(rc2))
                LogRel(("VMI: pgmPoolTrackUpdateGCPhys failed for GCPhys=%RGp: %Rrc\n", GCPhysForFlush, rc2));
#endif
        }
        else
        {
            /* Bulk clear (GCPhys == NIL): clear whole pool */
            pVM->pgm.s.cVmiPoolClears++;
            pgmR3PoolClearAllRendezvous(pVM, pVCpu, NULL);
            fFlushTLBs = true;
        }
        if (fFlushTLBs)
            PGM_INVL_ALL_VCPU_TLBS(pVM);
        IEMTlbInvalidateAllPhysicalAllCpus(pVM, pVCpu->idCpu, IEMTLBPHYSFLUSHREASON_MISC);
    }
    PGM_UNLOCK(pVM);
    return VINF_SUCCESS;
}
#endif /* VBOX_VMM_TARGET_X86 */


/** Releases a parked EMT and removes its intercepts during disconnect. */
static DECLCALLBACK(int) vmiR3ClearOnEmt(PVM pVM, PVMIR3 pThis)
{
#ifdef VBOX_VMM_TARGET_X86
    PVMCPU pVCpu = VMMGetCpu(pVM);
    vmiR3InterceptOnEmt(pVM, VMI_INTERCEPT_BREAKPOINT, 0, false);
    vmiR3InterceptOnEmt(pVM, VMI_INTERCEPT_SINGLESTEP, 0, false);
    vmiR3InterceptOnEmt(pVM, VMI_INTERCEPT_CR_WRITE, 0, false);
    vmiR3InterceptOnEmt(pVM, VMI_INTERCEPT_CR_WRITE, 3, false);
    vmiR3InterceptOnEmt(pVM, VMI_INTERCEPT_CR_WRITE, 4, false);
    for (uint32_t i = 0; i < pVCpu->hm.s.Vmi.cMsrs; i++) /* Clearing keeps the entries, see above. */
        vmiR3InterceptOnEmt(pVM, VMI_INTERCEPT_MSR_WRITE, pVCpu->hm.s.Vmi.aMsrs[i].idMsr, false);
    vmiR3InterceptOnEmt(pVM, VMI_INTERCEPT_PAGE_ACCESS, 0, false);
    vmiR3InterceptOnEmt(pVM, VMI_INTERCEPT_CPUID, 0, false);
    vmiR3InterceptOnEmt(pVM, VMI_INTERCEPT_DEBUG, 0, false);
    pVCpu->dbgf.s.fVmiFastStep = false;
    pVCpu->dbgf.s.fSingleSteppingRaw = false;
    /* fVmiStepped stays set: EM may still have to handle a VINF_EM_DBG_STEPPED, see DBGFCPU. */
    if (pVCpu->pgm.s.Vmi.idView != VMI_MEMORY_VIEW_DEFAULT)
    {
        pgmVmiSwitchEptView(pVCpu, VMI_MEMORY_VIEW_DEFAULT, false);
        ASMAtomicUoOrU64(&pVCpu->hm.s.fCtxChanged, HM_CHANGED_GUEST_CR3);
    }
    pVCpu->hm.s.Vmi.fSkipHit = false;
    pThis->paCpus[pVCpu->idCpu].fParked = false;
#else
    RT_NOREF(pVM, pThis);
#endif
    return VINF_SUCCESS;
}

/** Completes a private MTF step before EM can enter the guest again. */
VMMR3_INT_DECL(VBOXSTRICTRC) VMIR3CompleteFastStep(PVM pVM, PVMCPU pVCpu)
{
    RT_NOREF(pVM);
    Assert(pVCpu->dbgf.s.fVmiFastStep);
    uint16_t const idView = pVCpu->dbgf.s.idVmiFastStepNextView;
    bool const fIntercept = pVCpu->pgm.s.Vmi.fIntercept || pVCpu->dbgf.s.fVmiFastStepUnrestricted;
    pVCpu->dbgf.s.fVmiFastStep = false;
    pVCpu->dbgf.s.fVmiFastStepUnrestricted = false;
    pVCpu->dbgf.s.fSingleSteppingRaw = pVCpu->dbgf.s.fVmiSingleStep;
    /* fVmiStepped stays set: a second VINF_EM_DBG_STEPPED can follow (seen after a ring-3 port
       I/O instruction) and must not reach DBGF, which would stop the vCPU for a debugger. */
#ifndef VBOX_WITH_ONLY_PGM_NEM_MODE
    int const rc = pgmVmiSwitchEptView(pVCpu, idView, fIntercept);
    if (RT_FAILURE(rc))
        return rc;
    ASMAtomicUoOrU64(&pVCpu->hm.s.fCtxChanged, HM_CHANGED_GUEST_CR3);
#else
    pVCpu->pgm.s.Vmi.idView = idView;
    pVCpu->pgm.s.Vmi.fIntercept = fIntercept;
#endif
    return VINF_EM_RESCHEDULE;
}


/**
 * Removes page access restrictions and intercepts, releases parked vCPUs (a
 * page access retried then succeeds), then undoes the client's pause.
 */
static void vmiR3CleanupSession(PVMIR3 pThis)
{
    if (pThis->pbHiddenAllocated)
        RT_BZERO(pThis->pbHiddenAllocated, pThis->pUVM->pVM->pgm.s.cVmiHiddenPages);
#ifdef VBOX_VMM_TARGET_X86
    PVM const pVM = pThis->pUVM->pVM;
    if (   (pVM->pgm.s.bmVmiViews || pVM->pgm.s.cVmiRestrictedPages)
        && VMR3GetStateU(pThis->pUVM) < VMSTATE_POWERING_OFF)
    {
        VMIR3PAGEACCESSSET Req = {
            VMI_MEMORY_VIEW_DEFAULT, NIL_RTGCPHYS, VMI_PAGE_ACCESS_RWX, VINF_SUCCESS
        };
        int rc = VMMR3EmtRendezvous(pVM, VMMEMTRENDEZVOUS_FLAGS_TYPE_ONCE, vmiR3PageAccessSetRendezvous, &Req);
        if (RT_SUCCESS(rc) && pVM->pgm.s.bmVmiViews)
        {
            pVM->pgm.s.bmVmiViews = 0;
            ASMAtomicDecU32(&pVM->dbgf.s.cVmiIntercepts);
        }
        else if (RT_FAILURE(rc))
            LogRel(("VMI: Cannot remove the page access restrictions: %Rrc\n", rc));
    }
#endif
    for (uint32_t idCpu = 0; idCpu < pThis->pUVM->cCpus; idCpu++)
    {
        int rc = VMR3ReqCallWaitU(pThis->pUVM, idCpu, (PFNRT)vmiR3ClearOnEmt, 2, pThis->pUVM->pVM, pThis);
        if (RT_FAILURE(rc))
            LogRel(("VMI: Cannot clean up vCPU %u: %Rrc\n", idCpu, rc));
    }
    RTSemFastMutexRequest(pThis->hMtxEvents);
    pThis->cEvents = 0;
    pThis->iEventRead = pThis->iEventWrite;
    pThis->fReset = false;
    RTSemFastMutexRelease(pThis->hMtxEvents);
    if (pThis->fHold)
        vmiR3Unhold(pThis);
    if (vmiR3IsPausedByClient(pThis))
    {
        VMIR3RESUMECHECK Check;
        Check.pThis           = pThis;
        Check.cResumesAtPause = pThis->cResumesAtPause;
        int rc = VMR3ResumeIf(pThis->pUVM, VMRESUMEREASON_USER, vmiR3ResumeCheckOnEmt, &Check);
        if (RT_SUCCESS(rc))
            LogRel(("VMI: Resumed the VM paused by the disconnected client\n"));
        else if (rc != VERR_CANCELLED)
            LogRel(("VMI: Cannot resume the VM paused by the disconnected client: %Rrc (VM state %s)\n",
                    rc, VMR3GetStateName(VMR3GetStateU(pThis->pUVM))));
    }
    pThis->fPausedByClient = false;
}


/**
 * Drops the connected client after undoing its session state.
 */
static void vmiR3Disconnect(PVMIR3 pThis)
{
    vmiR3CleanupSession(pThis);
    LogRel(("VMI: Client disconnected\n"));
    RTSemFastMutexRequest(pThis->hMtxClient);
    close(pThis->fdClient);
    pThis->fdClient = -1;
    RTSemFastMutexRelease(pThis->hMtxClient);
    ASMAtomicWriteBool(&pThis->fHandshaked, false);
}


/**
 * Accepts a pending connection: it becomes the client if it is the only one
 * and runs as our user, otherwise it is told why and dropped.
 */
static void vmiR3Accept(PVMIR3 pThis)
{
    int fd;
    do
        fd = accept4(pThis->fdListen, NULL, NULL, SOCK_CLOEXEC);
    while (fd < 0 && errno == EINTR);
    if (fd < 0)
    {
        int const iErr = errno;
        /* The connection stays pending, so poll would report it again at once: back off. */
        if (iErr == EMFILE || iErr == ENFILE || iErr == ENOBUFS || iErr == ENOMEM)
            pThis->msAcceptResume = RTTimeMilliTS() + VMI_ACCEPT_BACKOFF_MS;
        LogRelMax(32, ("VMI: accept failed: errno=%d\n", iErr));
        return;
    }

    /* Bound every send, so a client that doesn't read cannot block the server. */
    struct timeval Tv;
    Tv.tv_sec  = VMI_SEND_TIMEOUT_MS / 1000;
    Tv.tv_usec = (VMI_SEND_TIMEOUT_MS % 1000) * 1000;
    int rcGreeting = VINF_SUCCESS;
    struct ucred Cred;
    RT_ZERO(Cred);
    socklen_t    cbCred = sizeof(Cred);
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &Tv, sizeof(Tv)) != 0)
    {
        close(fd);
        return;
    }
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &Cred, &cbCred) != 0)
        rcGreeting = RTErrConvertFromErrno(errno);
    else if (Cred.uid != geteuid())
    {
        LogRelMax(32, ("VMI: Refused client pid %d: uid %u is not ours\n", Cred.pid, Cred.uid));
        rcGreeting = VERR_ACCESS_DENIED;
    }
    else if (pThis->fdClient >= 0)
    {
        LogRelMax(32, ("VMI: Refused client pid %d: another client is connected\n", Cred.pid));
        rcGreeting = VERR_RESOURCE_BUSY;
    }

    VMIHELLO Hello;
    Hello.u32Magic        = VMI_MAGIC;
    Hello.u32Version      = VMI_VERSION;
    Hello.cVmiHiddenPages = pThis->pUVM && pThis->pUVM->pVM ? pThis->pUVM->pVM->pgm.s.cVmiHiddenPages : 0;
    Hello.u32Reserved     = 0;
    int rc = vmiR3Send(fd, 0 /*idReq*/, VMI_MSG_HELLO, 0 /*fFlags*/, rcGreeting, &Hello, sizeof(Hello));
    if (RT_SUCCESS(rc) && RT_SUCCESS(rcGreeting))
    {
        LogRel(("VMI: Client pid %d connected\n", Cred.pid));
        RTSemFastMutexRequest(pThis->hMtxClient);
        pThis->fdClient = fd;
        RTSemFastMutexRelease(pThis->hMtxClient);
        ASMAtomicWriteBool(&pThis->fHandshaked, false);
    }
    else
        close(fd);
}


/**
 * Handles a VMI_MSG_HELLO request.
 *
 * @returns false if the client must be disconnected.
 */
static bool vmiR3HandleHello(PVMIR3 pThis, VMIMSGHDR const *pHdr, size_t cbBody)
{
    if (pThis->fHandshaked)
        return RT_SUCCESS(vmiR3SendHello(pThis, pHdr->idReq, VMI_MSG_F_REPLY, VERR_WRONG_ORDER));
    if (cbBody != sizeof(VMIHELLO))
    {
        return false;
    }

    VMIHELLO Hello;
    memcpy(&Hello, (uint8_t const *)pHdr + sizeof(*pHdr), sizeof(Hello));
    int rcReply = VINF_SUCCESS;
    if (Hello.u32Magic != VMI_MAGIC)
        rcReply = VERR_INVALID_MAGIC;
    else if (Hello.u32Version != VMI_VERSION)
        rcReply = VERR_VERSION_MISMATCH;
    LogRel(("VMI: Handshake: client magic %#x version %u: %Rrc\n", Hello.u32Magic, Hello.u32Version, rcReply));

    int rc = vmiR3SendHello(pThis, pHdr->idReq, VMI_MSG_F_REPLY, rcReply);
    ASMAtomicWriteBool(&pThis->fHandshaked, RT_SUCCESS(rc) && RT_SUCCESS(rcReply));
    return pThis->fHandshaked;
}


/**
 * Handles a VMI_MSG_PHYS_READ request.
 *
 * Runs on the server thread.  The common all-RAM case is mapped under one PGM
 * lock acquisition.  If that fails (for example, because the batch includes
 * MMIO or an unassigned page), pages are mapped separately to retain a status
 * for each page.  Neither read-only mapping API delegates to an EMT.  MMIO and
 * special aliased MMIO pages are refused without touching the device.
 *
 * @returns false if the client must be disconnected.
 */
static bool vmiR3HandlePhysRead(PVMIR3 pThis, VMIMSGHDR const *pHdr, size_t cbBody)
{
    uint8_t const *pbRanges = (uint8_t const *)pHdr + sizeof(*pHdr);
    size_t const   cRanges  = cbBody / sizeof(VMIPHYSRANGE);

    /* Validate every range and size the reply before doing any PGM work. */
    int    rc     = cRanges && cbBody % sizeof(VMIPHYSRANGE) == 0 ? VINF_SUCCESS : VERR_INVALID_PARAMETER;
    size_t cPages = 0;
    size_t cbData = 0;
    for (size_t i = 0; i < cRanges && RT_SUCCESS(rc); i++)
    {
        VMIPHYSRANGE Range;
        memcpy(&Range, &pbRanges[i * sizeof(Range)], sizeof(Range));
        if (   !Range.cb
            || Range.u32Reserved
            || Range.GCPhys + Range.cb - 1 < Range.GCPhys)
            rc = VERR_INVALID_PARAMETER;
        else
        {
            cPages += ((Range.GCPhys + Range.cb - 1) >> GUEST_PAGE_SHIFT) - (Range.GCPhys >> GUEST_PAGE_SHIFT) + 1;
            cbData += Range.cb;
        }
    }
    if (RT_SUCCESS(rc) && cPages * sizeof(int32_t) + cbData > sizeof(pThis->abReply))
        rc = VERR_BUFFER_OVERFLOW;
    if (RT_FAILURE(rc))
        return RT_SUCCESS(vmiR3Send(pThis->fdClient, pHdr->idReq, pHdr->uType, VMI_MSG_F_REPLY, rc, NULL, 0));

    PRTGCPHYS        paGCPhys  = (PRTGCPHYS)RTMemTmpAlloc(cPages * sizeof(*paGCPhys));
    uint16_t         *pacbPages = (uint16_t *)RTMemTmpAlloc(cPages * sizeof(*pacbPages));
    void const      **papvPages = (void const **)RTMemTmpAlloc(cPages * sizeof(*papvPages));
    PPGMPAGEMAPLOCK  paLocks   = (PPGMPAGEMAPLOCK)RTMemTmpAlloc(cPages * sizeof(*paLocks));
    if (!paGCPhys || !pacbPages || !papvPages || !paLocks)
        rc = VERR_NO_TMP_MEMORY;

    size_t iPage = 0;
    for (size_t i = 0; i < cRanges && RT_SUCCESS(rc); i++)
    {
        VMIPHYSRANGE Range;
        memcpy(&Range, &pbRanges[i * sizeof(Range)], sizeof(Range));
        RTGCPHYS GCPhys = Range.GCPhys;
        size_t cbLeft = Range.cb;
        while (cbLeft)
        {
            paGCPhys[iPage] = GCPhys;
            size_t const cb = RT_MIN(cbLeft, GUEST_PAGE_SIZE - (GCPhys & GUEST_PAGE_OFFSET_MASK));
            pacbPages[iPage++] = (uint16_t)cb;
            GCPhys += cb;
            cbLeft -= cb;
        }
    }

    PVM      pVM    = pThis->pUVM->pVM;
    uint8_t *pbStat = pThis->abReply;
    uint8_t *pbData = &pThis->abReply[cPages * sizeof(int32_t)];
    if (RT_SUCCESS(rc))
        rc = PGMR3PhysBulkGCPhys2CCPtrReadOnlyExternal(pVM, (uint32_t)cPages, paGCPhys, papvPages, paLocks);
    if (RT_SUCCESS(rc))
    {
        for (iPage = 0; iPage < cPages; iPage++)
        {
            size_t const cb = pacbPages[iPage];
            int32_t const rcPage = VINF_SUCCESS; /* Normalize informational success statuses. */
            memcpy(pbStat, &rcPage, sizeof(rcPage));
            memcpy(pbData, papvPages[iPage], cb);
            pbStat += sizeof(rcPage);
            pbData += cb;
        }
        PGMPhysBulkReleasePageMappingLocks(pVM, (uint32_t)cPages, paLocks);
    }
    else if (rc != VERR_NO_TMP_MEMORY)
    {
        /* Bulk mapping releases its partial locks on failure.  Retry separately
           only then, so one unreadable page does not fail the request. */
        pbStat = pThis->abReply;
        pbData = &pThis->abReply[cPages * sizeof(int32_t)];
        for (iPage = 0; iPage < cPages; iPage++)
        {
            size_t const cb = pacbPages[iPage];
            void const *pvPage;
            PGMPAGEMAPLOCK Lock;
            int32_t rcPage = PGMR3PhysGCPhys2CCPtrReadOnlyExternal(pVM, paGCPhys[iPage], &pvPage, &Lock);
            if (RT_SUCCESS(rcPage))
            {
                memcpy(pbData, pvPage, cb);
                PGMPhysReleasePageMappingLock(pVM, &Lock);
                rcPage = VINF_SUCCESS;
            }
            else
                memset(pbData, 0, cb);
            memcpy(pbStat, &rcPage, sizeof(rcPage));
            pbStat += sizeof(rcPage);
            pbData += cb;
        }
        rc = VINF_SUCCESS;
    }

    RTMemTmpFree(paLocks);
    RTMemTmpFree(papvPages);
    RTMemTmpFree(pacbPages);
    RTMemTmpFree(paGCPhys);
    if (RT_FAILURE(rc))
        return RT_SUCCESS(vmiR3Send(pThis->fdClient, pHdr->idReq, pHdr->uType, VMI_MSG_F_REPLY, rc, NULL, 0));
    return RT_SUCCESS(vmiR3Send(pThis->fdClient, pHdr->idReq, pHdr->uType, VMI_MSG_F_REPLY, VINF_SUCCESS,
                                pThis->abReply, (size_t)(pbData - pThis->abReply)));
}


/**
 * Handles a VMI_MSG_PHYS_WRITE request.
 *
 * Validate the entire record before changing guest memory.  Writable PGM
 * mappings account for shared/zero and write-monitored pages; unlike
 * PGMR3PhysWriteExternal they reject MMIO and active access handlers.  Never
 * fall back to that API here: it can invoke a device's MMIO write handler.
 *
 * @returns false if the client must be disconnected.
 */
static bool vmiR3HandlePhysWrite(PVMIR3 pThis, VMIMSGHDR const *pHdr, size_t cbBody)
{
    uint8_t const *pbBody = (uint8_t const *)pHdr + sizeof(*pHdr);
    uint32_t cRanges = 0;
    if (cbBody >= sizeof(cRanges))
        memcpy(&cRanges, pbBody, sizeof(cRanges));

    int rc = cbBody >= sizeof(cRanges) && cRanges
           && cRanges <= (cbBody - sizeof(cRanges)) / sizeof(VMIPHYSRANGE)
           ? VINF_SUCCESS : VERR_INVALID_PARAMETER;
    size_t cPages = 0;
    size_t cbData = 0;
    if (RT_SUCCESS(rc))
    {
        for (uint32_t i = 0; i < cRanges; i++)
        {
            VMIPHYSRANGE Range;
            memcpy(&Range, pbBody + sizeof(cRanges) + i * sizeof(Range), sizeof(Range));
            if (   !Range.cb
                || Range.u32Reserved
                || Range.GCPhys + Range.cb - 1 < Range.GCPhys)
            {
                rc = VERR_INVALID_PARAMETER;
                break;
            }
            cPages += ((Range.GCPhys + Range.cb - 1) >> GUEST_PAGE_SHIFT) - (Range.GCPhys >> GUEST_PAGE_SHIFT) + 1;
            cbData += Range.cb;
        }
        if (RT_SUCCESS(rc) && cbData != cbBody - sizeof(cRanges) - cRanges * sizeof(VMIPHYSRANGE))
            rc = VERR_INVALID_PARAMETER;
        if (RT_SUCCESS(rc) && cPages * sizeof(int32_t) > sizeof(pThis->abReply))
            rc = VERR_BUFFER_OVERFLOW;
    }
    if (RT_FAILURE(rc))
        return RT_SUCCESS(vmiR3Send(pThis->fdClient, pHdr->idReq, pHdr->uType, VMI_MSG_F_REPLY, rc, NULL, 0));

    PVM pVM = pThis->pUVM->pVM;
    uint8_t const *pbData = pbBody + sizeof(cRanges) + cRanges * sizeof(VMIPHYSRANGE);
    uint8_t *pbStat = pThis->abReply;
    for (uint32_t i = 0; i < cRanges; i++)
    {
        VMIPHYSRANGE Range;
        memcpy(&Range, pbBody + sizeof(cRanges) + i * sizeof(Range), sizeof(Range));
        RTGCPHYS GCPhys = Range.GCPhys;
        size_t cbLeft = Range.cb;
        while (cbLeft)
        {
            size_t const cb = RT_MIN(cbLeft, GUEST_PAGE_SIZE - (GCPhys & GUEST_PAGE_OFFSET_MASK));
            PGMPAGETYPE const enmType = PGMPhysGetPageType(pVM, GCPhys);
            int32_t rcPage;
            if (enmType == PGMPAGETYPE_INVALID)
                rcPage = VERR_PGM_INVALID_GC_PHYSICAL_ADDRESS;
            else if (enmType != PGMPAGETYPE_RAM)
                rcPage = VERR_PGM_PHYS_PAGE_RESERVED;
            else
            {
                void *pvPage;
                PGMPAGEMAPLOCK Lock;
                rcPage = PGMR3PhysGCPhys2CCPtrExternal(pVM, GCPhys, &pvPage, &Lock);
                if (RT_SUCCESS(rcPage))
                {
                    /* Delegated mappings can race handler installation or a
                       remap; inspect the pinned page under the PGM lock. */
                    PGM_LOCK_VOID(pVM);
                    PPGMPAGE pPage = (PPGMPAGE)(Lock.uPageAndType & ~PGMPAGEMAPLOCK_TYPE_MASK);
                    PPGMPAGE pCurrentPage = pgmPhysGetPageSlow(pVM, GCPhys);
                    PGMPAGETYPE const enmMappedType = (PGMPAGETYPE)PGM_PAGE_GET_TYPE(pPage);
                    if (   pCurrentPage == pPage
                        && enmMappedType == PGMPAGETYPE_RAM
                        && !PGM_PAGE_HAS_ACTIVE_HANDLERS(pPage))
                    {
                        memcpy(pvPage, pbData, cb);
                        rcPage = VINF_SUCCESS;
                    }
                    else
                        rcPage = !pCurrentPage ? VERR_PGM_INVALID_GC_PHYSICAL_ADDRESS : VERR_PGM_PHYS_PAGE_RESERVED;
                    PGM_UNLOCK(pVM);
                    PGMPhysReleasePageMappingLock(pVM, &Lock);
                }
            }
            memcpy(pbStat, &rcPage, sizeof(rcPage));
            pbStat += sizeof(rcPage);
            pbData += cb;
            GCPhys += cb;
            cbLeft -= cb;
        }
    }
    return RT_SUCCESS(vmiR3Send(pThis->fdClient, pHdr->idReq, pHdr->uType, VMI_MSG_F_REPLY, VINF_SUCCESS,
                                pThis->abReply, (size_t)(pbStat - pThis->abReply)));
}


/**
 * Handles a VMI_MSG_RAM_RANGES request: the PGM RAM ranges that are not ad hoc
 * (ROM, MMIO, MMIO2), contiguous ones merged, sorted by address.
 *
 * @returns false if the client must be disconnected.
 */
static bool vmiR3HandleRamRanges(PVMIR3 pThis, VMIMSGHDR const *pHdr, size_t cbBody)
{
    uint32_t const cMax   = sizeof(pThis->abReply) / sizeof(VMIRAMRANGE);
    size_t   const cbList = RT_UOFFSETOF_DYN(PGMPHYSRANGES, aRanges[cMax]);
    PPGMPHYSRANGES pList  = NULL;
    size_t         cbReply = 0;
    int rc = cbBody ? VERR_INVALID_PARAMETER : VINF_SUCCESS;
    if (RT_SUCCESS(rc))
    {
        pList = (PPGMPHYSRANGES)RTMemTmpAlloc(cbList);
        rc = pList ? PGMR3PhysGetRamBootZeroedRanges(pThis->pUVM->pVM, pList, cMax) : VERR_NO_TMP_MEMORY;
    }
    if (RT_SUCCESS(rc))
    {
        /* PGM lists them from the highest address down, and merges the Hidden pages' range,
           the highest one, into the RAM range right below it: cut it off. */
        RTGCPHYS const GCPhysHidden = pThis->pUVM->pVM->pgm.s.cVmiHiddenPages
                                    ? pThis->pUVM->pVM->pgm.s.GCPhysVmiHidden : NIL_RTGCPHYS;
        uint64_t cReplyRanges = 0;
        for (uint64_t i = 0; i < pList->cRanges; i++)
        {
            PGMPHYSRANGE const *pSrc = &pList->aRanges[pList->cRanges - 1 - i];
            VMIRAMRANGE Range;
            Range.GCPhysFirst = pSrc->GCPhysStart;
            Range.GCPhysLast  = pSrc->GCPhysStart + (pSrc->cPages << GUEST_PAGE_SHIFT) - 1;
            if (GCPhysHidden >= Range.GCPhysFirst && GCPhysHidden <= Range.GCPhysLast)
            {
                if (GCPhysHidden == Range.GCPhysFirst)
                    continue;
                Range.GCPhysLast = GCPhysHidden - 1;
            }
            memcpy(&pThis->abReply[cReplyRanges++ * sizeof(Range)], &Range, sizeof(Range));
        }
        cbReply = cReplyRanges * sizeof(VMIRAMRANGE);
    }
    RTMemTmpFree(pList);
    return RT_SUCCESS(vmiR3Send(pThis->fdClient, pHdr->idReq, pHdr->uType, VMI_MSG_F_REPLY, rc, pThis->abReply, cbReply));
}


/**
 * Checks whether a pause or resume may be done in the current VM state.
 *
 * @returns VINF_SUCCESS, or VERR_VM_INVALID_VM_STATE if it is refused.
 * @param   pUVM        The user mode VM handle.
 * @param   fPause      Pause (true) or resume (false).
 * @param   pfDone      Set if the VM is in the target state already.
 */
static int vmiR3CheckPauseResume(PUVM pUVM, bool fPause, bool *pfDone)
{
    *pfDone = false;
    VMSTATE const enmState = VMR3GetStateU(pUVM);
    if (enmState == VMSTATE_RUNNING)
    {
        *pfDone = !fPause;
        return VINF_SUCCESS;
    }
    if (enmState != VMSTATE_SUSPENDED)
        return VERR_VM_INVALID_VM_STATE; /* Powering on or off, saving, live snapshot, teleporting, ... */

    /* Main suspends the VM for a configuration change (medium, network) with its
       state callback disabled, so it still shows the VM as running, and resumes
       it when done: neither a pause (Main would resume it) nor a resume (in the
       middle of the change) may count on that suspension. */
    VMSUSPENDREASON const enmReason = VMR3GetSuspendReason(pUVM);
    if (enmReason == VMSUSPENDREASON_RECONFIG)
        return VERR_VM_INVALID_VM_STATE;
    if (fPause)
    {
        *pfDone = true;
        return VINF_SUCCESS;
    }
    /* Like IConsole::Resume: the host resume resumes a VM suspended by the host's
       power management.  A teleport source is suspended with its disks handed
       over to the target: only Main may resume it, if the teleport fails. */
    if (   enmReason == VMSUSPENDREASON_HOST_SUSPEND
        || VMR3TeleportedAndNotFullyResumedYet(pUVM->pVM))
        return VERR_VM_INVALID_VM_STATE;
    return VINF_SUCCESS;
}


/**
 * Turns the client's hold into VirtualBox's standard suspend once it lasted
 * VMI_HOLD_SUSPEND_MS, so that a long pause shows in Main like IConsole::Pause
 * and users can resume it.  The suspend is the client's pause from then on
 * (fPausedByClient).  A VM that isn't running (suspended by someone else,
 * saving, ...) stays held, and the server thread tries again later.
 */
static void vmiR3HoldToSuspend(PVMIR3 pThis)
{
    PUVM const pUVM  = pThis->pUVM;
    bool       fDone = false;
    if (RT_SUCCESS(vmiR3CheckPauseResume(pUVM, true /*fPause*/, &fDone)) && !fDone)
    {
        /* Read before suspending: a resume between this and the suspend can only
           make the pause look like someone else's, never the reverse. */
        uint32_t const cResumes = ASMAtomicReadU32(&pThis->cResumes);
        int const rc = VMR3Suspend(pUVM, VMSUSPENDREASON_USER);
        Log(("VMI: Suspending the VM held for the client: %Rrc\n", rc));
        if (RT_SUCCESS(rc))
        {
            pThis->fPausedByClient = true;
            pThis->cResumesAtPause = cResumes;
            vmiR3Unhold(pThis); /* The EMTs see the suspended state. */
            return;
        }
    }
    pThis->msHoldStart = RTTimeMilliTS();
}


/**
 * Handles VMI_MSG_PAUSE and VMI_MSG_RESUME requests.
 *
 * A pause of the running VM holds every EMT out of guest code (vmiR3Hold),
 * which becomes VirtualBox's standard suspend if it lasts (vmiR3HoldToSuspend).
 * A resume ends the hold and resumes a suspended VM, as IConsole::Resume does.
 * Synchronous: the pause reply is sent once every EMT stopped executing guest
 * code.  Idempotent: pausing a paused VM and resuming a running one succeed
 * and do nothing, so one resume undoes any number of pauses, whoever made them.
 *
 * Runs on the server thread, which waits for the EMTs.
 *
 * @returns false if the client must be disconnected.
 */
static bool vmiR3HandlePauseResume(PVMIR3 pThis, VMIMSGHDR const *pHdr, size_t cbBody)
{
    PUVM       pUVM   = pThis->pUVM;
    bool const fPause = pHdr->uType == VMI_MSG_PAUSE;
    bool       fDone  = false;
    int rc = cbBody ? VERR_INVALID_PARAMETER : VINF_SUCCESS;
    if (RT_SUCCESS(rc) && pThis->fHold)
    {
        if (fPause)
            fDone = true;
        else
            vmiR3Unhold(pThis); /* Then resumes a suspend someone made meanwhile. */
    }
    if (RT_SUCCESS(rc) && !fDone)
        rc = vmiR3CheckPauseResume(pUVM, fPause, &fDone);
    if (RT_SUCCESS(rc) && !fDone)
    {
        rc = fPause ? vmiR3Hold(pThis) : VMR3Resume(pUVM, VMRESUMEREASON_USER);
        if (RT_SUCCESS(rc))
            rc = VINF_SUCCESS; /* Not the EM scheduling status. */
        else
        {
            /* Someone else may have paused or resumed it meanwhile. */
            int const rc2 = vmiR3CheckPauseResume(pUVM, fPause, &fDone);
            if (RT_FAILURE(rc2) || fDone)
                rc = rc2;
        }
        Log(("VMI: %s the VM for the client: %Rrc\n", fPause ? "Holding" : "Resuming", rc));
    }
    if (RT_SUCCESS(rc) && !fPause)
        pThis->fPausedByClient = false;
    return RT_SUCCESS(vmiR3Send(pThis->fdClient, pHdr->idReq, pHdr->uType, VMI_MSG_F_REPLY, rc, NULL, 0));
}


/**
 * Handles a VMI_MSG_VCPU_COUNT request.
 *
 * @returns false if the client must be disconnected.
 */
static bool vmiR3HandleVCpuCount(PVMIR3 pThis, VMIMSGHDR const *pHdr, size_t cbBody)
{
    if (cbBody)
        return RT_SUCCESS(vmiR3Send(pThis->fdClient, pHdr->idReq, pHdr->uType, VMI_MSG_F_REPLY, VERR_INVALID_PARAMETER,
                                    NULL, 0));
    uint32_t const cCpus = pThis->pUVM->cCpus;
    return RT_SUCCESS(vmiR3Send(pThis->fdClient, pHdr->idReq, pHdr->uType, VMI_MSG_F_REPLY, VINF_SUCCESS,
                                &cCpus, sizeof(cCpus)));
}


#ifdef VBOX_VMM_TARGET_X86

/** The MSRs of VMIX86REGS read with CPUMQueryGuestMsr and written with
 *  CPUMSetGuestMsr, in write order.  The APIC base is last: it is the only one
 *  whose old value may not be writable back (APIC mode transitions). */
static uint32_t const g_aidVmiMsrs[] =
{
    MSR_IA32_SYSENTER_CS, MSR_IA32_SYSENTER_ESP, MSR_IA32_SYSENTER_EIP, MSR_K6_STAR, MSR_K8_LSTAR, MSR_IA32_APICBASE,
    MSR_K8_CSTAR, MSR_K8_SF_MASK, MSR_K8_KERNEL_GS_BASE
};


/**
 * Gets the g_aidVmiMsrs values of a VMIX86REGS, in the same order.
 */
static void vmiR3RegsGetMsrValues(VMIX86REGS const *pRegs, uint64_t pauValues[RT_ELEMENTS(g_aidVmiMsrs)])
{
    pauValues[0] = pRegs->msrSysEnterCs;
    pauValues[1] = pRegs->msrSysEnterEsp;
    pauValues[2] = pRegs->msrSysEnterEip;
    pauValues[3] = pRegs->msrSTAR;
    pauValues[4] = pRegs->msrLSTAR;
    pauValues[5] = pRegs->msrApicBase;
    pauValues[6] = pRegs->msrCSTAR;
    pauValues[7] = pRegs->msrSfMask;
    pauValues[8] = pRegs->msrKernelGsBase;
    AssertCompile(RT_ELEMENTS(g_aidVmiMsrs) == 9);
}


/**
 * Reads a guest MSR, zero if the guest CPU doesn't have it (RDMSR would raise
 * \#GP).
 */
static uint64_t vmiR3QueryMsr(PVMCPU pVCpu, uint32_t idMsr)
{
    uint64_t uValue = 0;
    VBOXSTRICTRC rcStrict = CPUMQueryGuestMsr(pVCpu, idMsr, &uValue);
    return rcStrict == VINF_SUCCESS ? uValue : 0;
}


/**
 * Copies a segment register to its VMIX86SEG.
 */
static void vmiR3SegGet(VMIX86SEG *pDst, CPUMSELREG const *pSrc)
{
    pDst->u64Base  = pSrc->u64Base;
    pDst->u32Limit = pSrc->u32Limit;
    pDst->Sel      = pSrc->Sel;
}


/**
 * Reads the registers of the calling EMT's vCPU, the VMI_MSG_REGS_READ worker.
 *
 * @returns VBox status code.
 * @param   pVM         The cross context VM structure.
 * @param   pRegs       Where to return the registers.
 * @thread  The EMT of the vCPU.
 */
static DECLCALLBACK(int) vmiR3RegsReadOnEmt(PVM pVM, VMIX86REGS *pRegs)
{
    PVMCPU const pVCpu = VMMGetCpu(pVM);
    CPUM_IMPORT_EXTRN_RET(pVCpu, CPUMCTX_EXTRN_ALL);
    PCCPUMCTX const pCtx = &pVCpu->cpum.GstCtx;

    RT_BZERO(pRegs, sizeof(*pRegs));
    for (unsigned i = 0; i < RT_ELEMENTS(pRegs->aGRegs); i++)
        pRegs->aGRegs[i] = pCtx->aGRegs[i].u64;
    pRegs->rip            = pCtx->rip;
    pRegs->rflags         = pCtx->rflags.uBoth & CPUMX86EFLAGS_HW_MASK_64; /* CPUM keeps internal state in the rest. */
    pRegs->cr0            = pCtx->cr0;
    pRegs->cr2            = pCtx->cr2;
    pRegs->cr3            = pCtx->cr3;
    pRegs->cr4            = pCtx->cr4;
    pRegs->msrEFER        = pCtx->msrEFER;
    pRegs->msrSTAR        = vmiR3QueryMsr(pVCpu, MSR_K6_STAR);
    pRegs->msrLSTAR       = vmiR3QueryMsr(pVCpu, MSR_K8_LSTAR);
    pRegs->msrSysEnterCs  = vmiR3QueryMsr(pVCpu, MSR_IA32_SYSENTER_CS);
    pRegs->msrSysEnterEsp = vmiR3QueryMsr(pVCpu, MSR_IA32_SYSENTER_ESP);
    pRegs->msrSysEnterEip = vmiR3QueryMsr(pVCpu, MSR_IA32_SYSENTER_EIP);
    pRegs->msrApicBase    = vmiR3QueryMsr(pVCpu, MSR_IA32_APICBASE);
    pRegs->msrCSTAR       = vmiR3QueryMsr(pVCpu, MSR_K8_CSTAR);
    pRegs->msrSfMask      = vmiR3QueryMsr(pVCpu, MSR_K8_SF_MASK);
    pRegs->msrKernelGsBase = vmiR3QueryMsr(pVCpu, MSR_K8_KERNEL_GS_BASE);
    vmiR3SegGet(&pRegs->es,   &pCtx->es);
    vmiR3SegGet(&pRegs->cs,   &pCtx->cs);
    vmiR3SegGet(&pRegs->ss,   &pCtx->ss);
    vmiR3SegGet(&pRegs->ds,   &pCtx->ds);
    vmiR3SegGet(&pRegs->fs,   &pCtx->fs);
    vmiR3SegGet(&pRegs->gs,   &pCtx->gs);
    vmiR3SegGet(&pRegs->ldtr, &pCtx->ldtr);
    vmiR3SegGet(&pRegs->tr,   &pCtx->tr);
    pRegs->gdtr.u64Base   = pCtx->gdtr.pGdt;
    pRegs->gdtr.cbLimit   = pCtx->gdtr.cbGdt;
    pRegs->idtr.u64Base   = pCtx->idtr.pIdt;
    pRegs->idtr.cbLimit   = pCtx->idtr.cbIdt;
    return VINF_SUCCESS;
}


/**
 * Checks the reserved fields of a VMIX86REGS.
 */
static bool vmiR3RegsAreReservedZero(VMIX86REGS const *pRegs)
{
    VMIX86SEG const *apSegs[] = { &pRegs->es, &pRegs->cs, &pRegs->ss, &pRegs->ds, &pRegs->fs, &pRegs->gs, &pRegs->ldtr, &pRegs->tr };
    for (unsigned i = 0; i < RT_ELEMENTS(apSegs); i++)
        if (apSegs[i]->u16Reserved)
            return false;
    VMIX86DTR const *apDtrs[] = { &pRegs->gdtr, &pRegs->idtr };
    for (unsigned i = 0; i < RT_ELEMENTS(apDtrs); i++)
        if (apDtrs[i]->au16Reserved[0] || apDtrs[i]->au16Reserved[1] || apDtrs[i]->au16Reserved[2])
            return false;
    return true;
}


/**
 * Checks the values of a VMI_MSG_REGS_WRITE request that the CPU itself would
 * refuse to load (\#GP on POPF, MOV to CRx or WRMSR), checking the control
 * registers and EFER as a whole.  Values equal to the current ones are always
 * accepted, so that registers read earlier can be written back.  No side
 * effects: this runs before anything is written.  The MSRs are checked by
 * CPUMSetGuestMsr when written.
 */
static bool vmiR3RegsAreValid(PVMCPU pVCpu, PCCPUMCTX pCtx, VMIX86REGS const *pNew)
{
    PVM const pVM = pVCpu->CTX_SUFF(pVM);
    if (   pNew->rflags != (pCtx->rflags.uBoth & CPUMX86EFLAGS_HW_MASK_64)
        && (   !(pNew->rflags & X86_EFL_RA1_MASK)
            || (pNew->rflags & ~(uint64_t)(X86_EFL_LIVE_MASK | X86_EFL_RA1_MASK))))
        return false;

    if (   pNew->cr3 != pCtx->cr3
        && (pNew->cr3 & (UINT64_MAX << pVM->cpum.ro.GuestFeatures.cMaxPhysAddrWidth)))
        return false;

    uint64_t const uCr0  = pNew->cr0;
    uint64_t const uCr4  = pNew->cr4;
    uint64_t const uEfer = pNew->msrEFER;
    bool const fModeChanged = uCr0 != pCtx->cr0 || uCr4 != pCtx->cr4 || uEfer != pCtx->msrEFER;
    if (fModeChanged)
    {
        bool const fLma = RT_BOOL(uEfer & MSR_K6_EFER_LMA);
        if (   (uCr0 & ~CPUMGetGuestCR0ValidMask())
            || ((uCr0 & X86_CR0_PG) && !(uCr0 & X86_CR0_PE))
            || ((uCr0 & X86_CR0_NW) && !(uCr0 & X86_CR0_CD))
            || (uCr4 & ~CPUMGetGuestCR4ValidMask(pVM))
            || (uEfer & ~CPUMGetGuestEferMsrValidMask(pVM))
            /* EFER.LMA is CR0.PG and EFER.LME, long mode needs PAE, and PCIDE long mode. */
            || fLma != ((uCr0 & X86_CR0_PG) && (uEfer & MSR_K6_EFER_LME))
            || (fLma && !(uCr4 & X86_CR4_PAE))
            || ((uCr4 & X86_CR4_PCIDE) && !fLma))
            return false;
    }

    /* PAE paging loads the PDPTEs at CR3 (MOV to CR0, CR3, CR4): they must be in
       memory and have no reserved bits set.  Mapping them changes CPUM and PGM
       state, so they are only read and checked here. */
    if (   (fModeChanged || pNew->cr3 != pCtx->cr3)
        && CPUMIsPaePagingEnabled(uCr0, uCr4, uEfer))
    {
        X86PDPE aPdpes[X86_PG_PAE_PDPE_ENTRIES];
        int rc = PGMPhysSimpleReadGCPhys(pVM, aPdpes, pNew->cr3 & X86_CR3_PAE_PAGE_MASK, sizeof(aPdpes));
        if (RT_FAILURE(rc) || !PGMGstArePaePdpesValid(pVCpu, aPdpes))
            return false;
    }
    return true;
}


/**
 * Writes the changed MSRs of a VMI_MSG_REGS_WRITE request in g_aidVmiMsrs order.
 *
 * @returns VBox status code, VERR_INVALID_PARAMETER if the guest CPU refuses a
 *          value (WRMSR would raise \#GP).
 * @param   pVCpu       The cross context virtual CPU structure.
 * @param   pauOld      The current values.
 * @param   pauNew      The new values.
 * @param   pcDone      Where to return how many of them were processed, for
 *                      vmiR3MsrsUndo.
 */
static int vmiR3MsrsSet(PVMCPU pVCpu, uint64_t const *pauOld, uint64_t const *pauNew, size_t *pcDone)
{
    for (size_t i = 0; i < RT_ELEMENTS(g_aidVmiMsrs); i++)
    {
        *pcDone = i;
        if (pauNew[i] == pauOld[i])
            continue;
        VBOXSTRICTRC rcStrict = CPUMSetGuestMsr(pVCpu, g_aidVmiMsrs[i], pauNew[i]);
        if (rcStrict != VINF_SUCCESS)
        {
            if (rcStrict == VERR_CPUM_RAISE_GP_0)
                return VERR_INVALID_PARAMETER;
            return RT_FAILURE(VBOXSTRICTRC_VAL(rcStrict)) ? VBOXSTRICTRC_VAL(rcStrict) : VERR_IPE_UNEXPECTED_INFO_STATUS;
        }
    }
    *pcDone = RT_ELEMENTS(g_aidVmiMsrs);
    return VINF_SUCCESS;
}


/**
 * Writes back the old values of the first @a cMsrs MSRs vmiR3MsrsSet processed.
 */
static void vmiR3MsrsUndo(PVMCPU pVCpu, uint64_t const *pauOld, uint64_t const *pauNew, size_t cMsrs)
{
    while (cMsrs-- > 0)
        if (pauNew[cMsrs] != pauOld[cMsrs])
        {
            VBOXSTRICTRC rcStrict = CPUMSetGuestMsr(pVCpu, g_aidVmiMsrs[cMsrs], pauOld[cMsrs]);
            if (rcStrict != VINF_SUCCESS)
                LogRel(("VMI: Failed to restore MSR %#x of vCPU %u to %#RX64: %Rrc\n",
                        g_aidVmiMsrs[cMsrs], pVCpu->idCpu, pauOld[cMsrs], VBOXSTRICTRC_VAL(rcStrict)));
        }
}


/**
 * Writes a segment register from its VMIX86SEG, if it changed, as raw state:
 * no descriptor table load, the attributes are kept, and the hidden part is
 * marked valid for the new selector.
 */
static void vmiR3SegSet(PVMCPU pVCpu, PCPUMSELREG pSeg, VMIX86SEG const *pNew, uint32_t fChanged)
{
    if (   pSeg->Sel      == pNew->Sel
        && pSeg->u64Base  == pNew->u64Base
        && pSeg->u32Limit == pNew->u32Limit)
        return;
    pSeg->Sel      = pNew->Sel;
    pSeg->ValidSel = pNew->Sel;
    pSeg->fFlags   = CPUMSELREG_FLAGS_VALID;
    pSeg->u64Base  = pNew->u64Base;
    pSeg->u32Limit = pNew->u32Limit;
    CPUMSetChangedFlags(pVCpu, CPUM_CHANGED_HIDDEN_SEL_REGS | fChanged);
}


/**
 * Writes the registers of the calling EMT's vCPU, the VMI_MSG_REGS_WRITE
 * worker.
 *
 * Running on the vCPU's EMT, the write happens between two guest instructions
 * of that vCPU, all registers at once.  Nothing is written if a value is
 * refused.  Registers keeping their value are not touched, so that unchanged
 * control registers and MSRs have no side effects.  Changes to the paging
 * registers are propagated to PGM like MOV to CRx does, and HM reloads the
 * whole state before the next VM-entry.
 *
 * @returns VBox status code.
 * @param   pVM         The cross context VM structure.
 * @param   pNew        The registers to write.
 * @thread  The EMT of the vCPU.
 */
static DECLCALLBACK(int) vmiR3RegsWriteOnEmt(PVM pVM, VMIX86REGS const *pNew)
{
    PVMCPU const  pVCpu    = VMMGetCpu(pVM);
    VMSTATE const enmState = VMR3GetState(pVM);
    if (enmState != VMSTATE_RUNNING && enmState != VMSTATE_SUSPENDED)
        return VERR_VM_INVALID_VM_STATE; /* Saving, teleporting, powering off, ...: the state may be gone already. */
    CPUM_IMPORT_EXTRN_RET(pVCpu, CPUMCTX_EXTRN_ALL);
    PCPUMCTX const pCtx = &pVCpu->cpum.GstCtx;
    if (!vmiR3RegsAreValid(pVCpu, pCtx, pNew))
        return VERR_INVALID_PARAMETER;

    /*
     * What may still fail comes first and is undone on failure: the MSRs, which
     * only WRMSR checks, the APIC base last as it may not be undoable, then
     * mapping the paging structures at the new CR3, before the mode change, like
     * MOV to CRx, which was checked above already.
     */
    uint64_t auOld[RT_ELEMENTS(g_aidVmiMsrs)];
    uint64_t auNew[RT_ELEMENTS(g_aidVmiMsrs)];
    for (size_t i = 0; i < RT_ELEMENTS(g_aidVmiMsrs); i++)
        auOld[i] = vmiR3QueryMsr(pVCpu, g_aidVmiMsrs[i]);
    vmiR3RegsGetMsrValues(pNew, auNew);
    size_t cMsrsDone = 0;
    int rc = vmiR3MsrsSet(pVCpu, auOld, auNew, &cMsrsDone);

    uint64_t const uOldEfer       = pCtx->msrEFER;
    bool const     fModeChanged   = pNew->cr0 != pCtx->cr0 || pNew->cr4 != pCtx->cr4 || pNew->msrEFER != uOldEfer;
    bool const     fPagingChanged = fModeChanged || pNew->cr3 != pCtx->cr3;
    if (RT_SUCCESS(rc) && fPagingChanged && CPUMIsPaePagingEnabled(pNew->cr0, pNew->cr4, pNew->msrEFER))
    {
        rc = PGMGstMapPaePdpesAtCr3(pVCpu, pNew->cr3);
        if (RT_FAILURE(rc)) /* MOV to CRx raises #GP(0); checked above, so unlikely. */
            rc = VERR_INVALID_PARAMETER;
    }
    if (RT_SUCCESS(rc) && fPagingChanged)
        rc = PGMFlushTLB(pVCpu, pNew->cr3, true /*fGlobal*/);
    if (RT_FAILURE(rc))
    {
        vmiR3MsrsUndo(pVCpu, auOld, auNew, cMsrsDone);
        HMNotifyGuestCtxChanged(pVCpu);
        return rc;
    }

    /*
     * The rest cannot fail.
     */
    for (unsigned i = 0; i < RT_ELEMENTS(pNew->aGRegs); i++)
        pCtx->aGRegs[i].u64 = pNew->aGRegs[i];
    pCtx->rip          = pNew->rip;
    pCtx->rflags.uBoth = (pCtx->rflags.uBoth & ~CPUMX86EFLAGS_HW_MASK_64) | pNew->rflags;

    vmiR3SegSet(pVCpu, &pCtx->es,   &pNew->es,   0);
    vmiR3SegSet(pVCpu, &pCtx->cs,   &pNew->cs,   0);
    vmiR3SegSet(pVCpu, &pCtx->ss,   &pNew->ss,   0);
    vmiR3SegSet(pVCpu, &pCtx->ds,   &pNew->ds,   0);
    vmiR3SegSet(pVCpu, &pCtx->fs,   &pNew->fs,   0);
    vmiR3SegSet(pVCpu, &pCtx->gs,   &pNew->gs,   0);
    vmiR3SegSet(pVCpu, &pCtx->ldtr, &pNew->ldtr, CPUM_CHANGED_LDTR);
    vmiR3SegSet(pVCpu, &pCtx->tr,   &pNew->tr,   CPUM_CHANGED_TR);
    if (pNew->gdtr.u64Base != pCtx->gdtr.pGdt || pNew->gdtr.cbLimit != pCtx->gdtr.cbGdt)
        CPUMSetGuestGDTR(pVCpu, pNew->gdtr.u64Base, pNew->gdtr.cbLimit);
    if (pNew->idtr.u64Base != pCtx->idtr.pIdt || pNew->idtr.cbLimit != pCtx->idtr.cbIdt)
        CPUMSetGuestIDTR(pVCpu, pNew->idtr.u64Base, pNew->idtr.cbLimit);

    if (pNew->cr2 != pCtx->cr2)
        CPUMSetGuestCR2(pVCpu, pNew->cr2);
    if (fPagingChanged)
    {
        CPUMSetGuestCR0(pVCpu, pNew->cr0);
        CPUMSetGuestCR4(pVCpu, pNew->cr4);
        CPUMSetGuestCR3(pVCpu, pNew->cr3);
        if (pNew->msrEFER != uOldEfer)
            CPUMSetGuestEferMsrNoChecks(pVCpu, uOldEfer, pNew->msrEFER);
        if (fModeChanged)
        {
            rc = PGMChangeMode(pVCpu, pCtx->cr0, pCtx->cr4, pCtx->msrEFER, false /*fForce*/);
            if (RT_FAILURE(rc))
                LogRel(("VMI: Paging mode change of vCPU %u failed: %Rrc\n", pVCpu->idCpu, rc));
        }
        HMFlushTlb(pVCpu);
    }
    HMNotifyGuestCtxChanged(pVCpu);
    return RT_FAILURE(rc) ? rc : VINF_SUCCESS;
}


/**
 * Handles VMI_MSG_REGS_READ and VMI_MSG_REGS_WRITE requests: one request to the
 * vCPU's EMT, which the server thread waits for.
 *
 * @returns false if the client must be disconnected.
 */
static bool vmiR3HandleRegs(PVMIR3 pThis, VMIMSGHDR const *pHdr, size_t cbBody)
{
    PUVM       pUVM   = pThis->pUVM;
    bool const fWrite = pHdr->uType == VMI_MSG_REGS_WRITE;
    VMIVCPUREQ Req;
    VMIX86REGS Regs;
    RT_ZERO(Regs);
    int        rc     = VERR_INVALID_PARAMETER;
    if (cbBody == sizeof(Req) + (fWrite ? sizeof(Regs) : 0))
    {
        uint8_t const *pbBody = (uint8_t const *)pHdr + sizeof(*pHdr);
        memcpy(&Req, pbBody, sizeof(Req));
        if (fWrite)
            memcpy(&Regs, &pbBody[sizeof(Req)], sizeof(Regs));
        if (Req.u32Reserved || (fWrite && !vmiR3RegsAreReservedZero(&Regs)))
            rc = VERR_INVALID_PARAMETER;
        else if (Req.idCpu >= pUVM->cCpus)
            rc = VERR_INVALID_CPU_ID;
        else if (fWrite)
            rc = VMR3ReqCallWaitU(pUVM, Req.idCpu, (PFNRT)vmiR3RegsWriteOnEmt, 2, pUVM->pVM, &Regs);
        else
            rc = VMR3ReqCallWaitU(pUVM, Req.idCpu, (PFNRT)vmiR3RegsReadOnEmt, 2, pUVM->pVM, &Regs);
        Log(("VMI: %s the registers of vCPU %u: %Rrc\n", fWrite ? "Writing" : "Reading", Req.idCpu, rc));
    }
    if (RT_SUCCESS(rc))
        rc = VINF_SUCCESS;
    return RT_SUCCESS(vmiR3Send(pThis->fdClient, pHdr->idReq, pHdr->uType, VMI_MSG_F_REPLY, rc,
                                &Regs, RT_SUCCESS(rc) && !fWrite ? sizeof(Regs) : 0));
}


/**
 * Runs the instruction of an emulation reply on the parked EMT, once (a REP
 * string instruction with all its iterations), with every page access
 * restriction ignored.
 *
 * On failure the registers and journaled RAM writes are restored.
 *
 * @returns VBox status code, the failure to report if IEM could not run it.
 * @param   pVCpu       The cross context virtual CPU structure of the calling EMT.
         * @param   uAction     VMI_EVENT_REPLY_EMULATE, _EMULATE_READ_DATA, _EMULATE_INSN or _EMULATE_NOWRITE.
 * @param   pbData      The read data or instruction bytes.
 * @param   cbData      Their size (validated).
 * @param   prcEmulated Where to store IEM's status on success.
 */
static int vmiR3Emulate(PVMCPU pVCpu, uint32_t uAction, uint8_t const *pbData, uint32_t cbData, int32_t *prcEmulated)
{
    Assert(pVCpu->pgm.s.Vmi.pvJournal == NULL);
    CPUM_IMPORT_EXTRN_RET(pVCpu, CPUMCTX_EXTRN_ALL);
    /* DIS reads the guest opcode before IEM's checked bounce buffers are active. */
    RTGCPTR const GCPtrRip = CPUMGetGuestFlatPC(pVCpu);
    RTGCPHYS GCPhysRip;
    if (   RT_FAILURE(PGMPhysGCPtr2GCPhys(pVCpu, GCPtrRip, &GCPhysRip))
        || !PGMPhysVmiIsEmulationRam(pVCpu->CTX_SUFF(pVM), GCPhysRip, VMI_PAGE_ACCESS_X))
        return VERR_NOT_SUPPORTED;
    if (   uAction != VMI_EVENT_REPLY_EMULATE_INSN
        && (GCPtrRip & GUEST_PAGE_OFFSET_MASK) > GUEST_PAGE_SIZE - 15 /* longest x86 instruction */)
    {
        RTGCPHYS GCPhysNext;
        if (   RT_FAILURE(PGMPhysGCPtr2GCPhys(pVCpu, (GCPtrRip | GUEST_PAGE_OFFSET_MASK) + 1, &GCPhysNext))
            || !PGMPhysVmiIsEmulationRam(pVCpu->CTX_SUFF(pVM), GCPhysNext, VMI_PAGE_ACCESS_X))
            return VERR_NOT_SUPPORTED;
    }
    /*
     * Privileged, port-I/O and interrupt instructions can change device or
     * VM state that a RAM journal cannot restore after an IEM failure.
     */
    DISSTATE Dis;
    RT_ZERO(Dis); /* pCurInstr stays NULL if disassembly fails */
    unsigned cbInstr = 0;
    int rcDis;
    if (uAction == VMI_EVENT_REPLY_EMULATE_INSN)
        rcDis = DISInstrWithPrefetchedBytes((RTUINTPTR)CPUMGetGuestFlatPC(pVCpu), CPUMGetGuestDisMode(pVCpu),
                                           DISOPTYPE_ALL, pbData, cbData, NULL, NULL, &Dis, &cbInstr);
    else
    {
        /* The bytes IEM will fetch: through the Active view's Remap (EMInterpretDisasCurrent reads
           the source page), so an int3 or privileged instruction of a Remap target is classified as such. */
        uint8_t abInstr[15];
        size_t  cbRead = 0;
        while (cbRead < sizeof(abInstr))
        {
            RTGCPHYS GCPhys;
            if (RT_FAILURE(PGMPhysGCPtr2GCPhys(pVCpu, GCPtrRip + cbRead, &GCPhys)))
                break;
            GCPhys = PGMPhysVmiGetRemap(pVCpu, GCPhys);
            size_t const cbChunk = RT_MIN(sizeof(abInstr) - cbRead, GUEST_PAGE_SIZE - (GCPhys & GUEST_PAGE_OFFSET_MASK));
            if (RT_FAILURE(PGMPhysSimpleReadGCPhys(pVCpu->CTX_SUFF(pVM), &abInstr[cbRead], GCPhys, cbChunk)))
                break;
            cbRead += cbChunk;
        }
        rcDis = cbRead
              ? DISInstrWithPrefetchedBytes((RTUINTPTR)GCPtrRip, CPUMGetGuestDisMode(pVCpu), DISOPTYPE_ALL,
                                            abInstr, cbRead, NULL, NULL, &Dis, &cbInstr)
              : VERR_PAGE_NOT_PRESENT;
    }
    bool const fInt3 = Dis.pCurInstr && Dis.pCurInstr->uOpcode == OP_INT3;
    uint32_t const fUnsafe = DISOPTYPE_DANGEROUS | DISOPTYPE_PORTIO | DISOPTYPE_PRIVILEGED
                           | DISOPTYPE_INTERRUPT | DISOPTYPE_INHIBIT_IRQS;
    if (   RT_FAILURE(rcDis)
        || !Dis.pCurInstr
        || ((Dis.pCurInstr->fOpType & fUnsafe) && !fInt3))
        return VERR_NOT_SUPPORTED;
    bool const fRep = RT_BOOL(Dis.x86.fPrefix & (DISPREFIX_REP | DISPREFIX_REPNE));
    PCPUMCTX pCtxSaved = (PCPUMCTX)RTMemTmpAlloc(sizeof(*pCtxSaved));
    AssertReturn(pCtxSaved, VERR_NO_TMP_MEMORY);
    *pCtxSaved = pVCpu->cpum.GstCtx;

    pVCpu->pgm.s.Vmi.fEmulating = true;
    if (uAction == VMI_EVENT_REPLY_EMULATE_READ_DATA)
    {
        pVCpu->pgm.s.Vmi.pbReadData  = pbData;
        pVCpu->pgm.s.Vmi.offReadData = 0;
        pVCpu->pgm.s.Vmi.cbReadData  = (uint16_t)cbData;
    }
    IEMTlbInvalidateAll(pVCpu); /* Every page must be checked and bounce buffered. */
    VBOXSTRICTRC rcStrict;
    if (uAction != VMI_EVENT_REPLY_EMULATE_INSN && TRPMHasTrap(pVCpu))
        rcStrict = IEMInjectTrpmEvent(pVCpu); /* The access delivered an interrupt or exception. */
    else
    {
        /* IEM yields a REP string instruction between iterations with RIP unchanged: run the rest
           here, so that the journal and EMULATE_NOWRITE cover every iteration.  Past the bound the
           instruction stays interrupted between iterations, as on hardware, and the guest resumes it. */
        uint32_t cSteps = 0;
        do
            rcStrict = uAction == VMI_EVENT_REPLY_EMULATE_INSN
                     ? IEMExecOneWithPrefetchedByPC(pVCpu, GCPtrRip, pbData, cbData)
                     : IEMExecOne(pVCpu);
        while (   fRep
               && rcStrict == VINF_SUCCESS
               && CPUMGetGuestFlatPC(pVCpu) == GCPtrRip
               && ++cSteps < _64K);
    }
    pVCpu->pgm.s.Vmi.fEmulating = false;
    pVCpu->pgm.s.Vmi.cbReadData = 0;
    pVCpu->pgm.s.Vmi.pbReadData = NULL;
    bool const fCompleted = rcStrict == VINF_SUCCESS || rcStrict == VINF_EM_RESCHEDULE
                         || (fInt3 && rcStrict == VINF_EM_DBG_BREAKPOINT);
    bool const fCommit = fCompleted && uAction != VMI_EVENT_REPLY_EMULATE_NOWRITE;
    PGMPhysVmiEndEmulation(pVCpu, fCommit);
    IEMTlbInvalidateAll(pVCpu);

    int rc = VINF_SUCCESS;
    if (!fCompleted)
    {
        int const rcFailure = RT_FAILURE(VBOXSTRICTRC_VAL(rcStrict)) ? VBOXSTRICTRC_VAL(rcStrict) : VERR_EM_INTERPRETER;
        LogRel(("VMI: Cannot emulate the instruction of vCPU %u at %RGv: %Rrc\n",
                pVCpu->idCpu, CPUMGetGuestFlatPC(pVCpu), rcFailure));
        pVCpu->dbgf.s.fVmiBpHit = false;
        pVCpu->cpum.GstCtx = *pCtxSaved;
        HMNotifyGuestCtxChanged(pVCpu);
        rc = rcFailure;
    }
    else
        *prcEmulated = VBOXSTRICTRC_VAL(rcStrict);
    RTMemTmpFree(pCtxSaved);
    return rc;
}

/** Data for emulation while the other EMTs wait at the rendezvous. */
typedef struct VMIR3EMULATE
{
    VMCPUID            idCpu;
    uint32_t           uAction;
    uint8_t const     *pbData;
    uint32_t           cbData;
    int32_t           *prcEmulated;
    int                rc;
} VMIR3EMULATE;


static DECLCALLBACK(VBOXSTRICTRC) vmiR3EmulateRendezvous(PVM pVM, PVMCPU pVCpu, void *pvUser)
{
    RT_NOREF(pVM);
    VMIR3EMULATE *pReq = (VMIR3EMULATE *)pvUser;
    if (pVCpu->idCpu == pReq->idCpu)
        pReq->rc = vmiR3Emulate(pVCpu, pReq->uAction, pReq->pbData, pReq->cbData, pReq->prcEmulated);
    return VINF_SUCCESS;
}

#endif /* VBOX_VMM_TARGET_X86 */

/**
 * Accepts an event reply on the parked vCPU's EMT; an emulation reply runs the
 * instruction here, so that its failure leaves the vCPU parked.
 *
 * @returns VBox status code for the reply.
 * @param   pVM     The cross context VM structure.
 * @param   pThis   The VBoxVMI instance.
 * @param   pReq    The reply, validated but for the event it applies to.
 * @param   pbData  The bytes following it.
 */
static DECLCALLBACK(int) vmiR3ReplyOnEmt(PVM pVM, PVMIR3 pThis, VMIEVENTREPLY const *pReq, uint8_t const *pbData)
{
    PVMCPU pVCpu = VMMGetCpu(pVM);
    PVMIR3CPU const pCpu = &pThis->paCpus[pVCpu->idCpu];
    if (!pCpu->fParked)
        return VERR_INVALID_STATE;
    if (pCpu->fInjectedPf && (pReq->uAction != VMI_EVENT_REPLY_CONTINUE || pReq->fFlags))
        return VERR_INVALID_PARAMETER;
    bool const fFastStep = RT_BOOL(pReq->fFlags & VMI_EVENT_REPLY_F_FAST_STEP);
    bool const fUnrestrictedStep = RT_BOOL(pReq->fFlags & VMI_EVENT_REPLY_F_UNRESTRICTED_STEP);
    if (fUnrestrictedStep && pCpu->uKind != VMI_INTERCEPT_PAGE_ACCESS)
        return VERR_INVALID_PARAMETER;
    if (fFastStep || fUnrestrictedStep)
    {
        if (   pCpu->fInjectedPf || pVCpu->dbgf.s.fVmiFastStep
            || pReq->uAction != VMI_EVENT_REPLY_CONTINUE
            || (pReq->fFlags & VMI_EVENT_REPLY_F_REINJECT)
            || (fFastStep && pReq->idView == VMI_MEMORY_VIEW_KEEP)
            || (pCpu->uKind != VMI_INTERCEPT_BREAKPOINT && pCpu->uKind != VMI_INTERCEPT_PAGE_ACCESS
                && pCpu->uKind != VMI_INTERCEPT_CR_WRITE && pCpu->uKind != VMI_INTERCEPT_MSR_WRITE)
            || pVM->dbgf.s.fAttached
            || !HMR3IsVmxEnabled(pVM->pUVM)
            || !(pVM->hm.s.ForR3.vmx.Msrs.ProcCtls.n.allowed1 & VMX_PROC_CTLS_MONITOR_TRAP_FLAG))
            return VERR_NOT_SUPPORTED;
    }
    switch (pReq->uAction)
    {
        case VMI_EVENT_REPLY_CONTINUE:
            if ((pReq->fFlags & VMI_EVENT_REPLY_F_REINJECT) && pCpu->uKind != VMI_INTERCEPT_BREAKPOINT && pCpu->uKind != VMI_INTERCEPT_DEBUG)
                return VERR_INVALID_PARAMETER;
            break;
        case VMI_EVENT_REPLY_EMULATE:
        case VMI_EVENT_REPLY_EMULATE_NOWRITE:
        case VMI_EVENT_REPLY_EMULATE_READ_DATA:
            if (pCpu->uKind != VMI_INTERCEPT_PAGE_ACCESS)
                return VERR_INVALID_PARAMETER;
            break;
        default:
            if (pCpu->uKind != VMI_INTERCEPT_BREAKPOINT)
                return VERR_INVALID_PARAMETER;
            break;
    }
    if (pReq->idView != VMI_MEMORY_VIEW_KEEP && pReq->idView != pVCpu->pgm.s.Vmi.idView)
    {
#ifndef VBOX_WITH_ONLY_PGM_NEM_MODE
        int rc = pgmVmiSwitchEptView(pVCpu, pReq->idView, pVCpu->pgm.s.Vmi.fIntercept);
        if (RT_FAILURE(rc))
            return rc;
        ASMAtomicUoOrU64(&pVCpu->hm.s.fCtxChanged, HM_CHANGED_GUEST_CR3);
#else
        pVCpu->pgm.s.Vmi.idView = pReq->idView;
#endif
    }
    if (pReq->uAction != VMI_EVENT_REPLY_CONTINUE)
    {
#ifdef VBOX_VMM_TARGET_X86
        VMIR3EMULATE Emulate = { pVCpu->idCpu, pReq->uAction, pbData, pReq->cbData, &pCpu->rcEmulated, VINF_SUCCESS };
        int rc = VMMR3EmtRendezvous(pVM, VMMEMTRENDEZVOUS_FLAGS_TYPE_ONE_BY_ONE, vmiR3EmulateRendezvous, &Emulate);
        if (RT_SUCCESS(rc))
            rc = Emulate.rc;
        if (RT_FAILURE(rc))
            return rc;
        pCpu->fEmulated = true;
#else
        RT_NOREF(pbData);
        return VERR_NOT_SUPPORTED;
#endif
    }
    if (fFastStep || fUnrestrictedStep)
    {
        if (fUnrestrictedStep)
        {
            /* The view's unwatched EPT for one instruction; VMIR3CompleteFastStep restores the intercept. */
#ifndef VBOX_WITH_ONLY_PGM_NEM_MODE
            int rc = pgmVmiSwitchEptView(pVCpu, pVCpu->pgm.s.Vmi.idView, false);
            if (RT_FAILURE(rc))
                return rc;
            ASMAtomicUoOrU64(&pVCpu->hm.s.fCtxChanged, HM_CHANGED_GUEST_CR3);
#else
            pVCpu->pgm.s.Vmi.fIntercept = false;
#endif
            pVCpu->dbgf.s.fVmiFastStepUnrestricted = true;
        }
        pVCpu->dbgf.s.idVmiFastStepNextView = fFastStep ? pReq->idNextView : pVCpu->pgm.s.Vmi.idView;
        pVCpu->dbgf.s.fVmiFastStep = true;
        pVCpu->dbgf.s.fSingleSteppingRaw = true;
        pVCpu->dbgf.s.fVmiStepped = true;
    }
    pCpu->fReinject = RT_BOOL(pReq->fFlags & VMI_EVENT_REPLY_F_REINJECT);
    pCpu->fParked = false;
    return VINF_SUCCESS;
}


/**
 * Wakes the server thread up, for an event or termination.
 */
static void vmiR3Wakeup(PVMIR3 pThis)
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


/**
 * Ends the client's session at a VM reset.
 *
 * Called by every EMT in the reset rendezvous, which runs them one after the
 * other with EMT(0) last, before the VM components reset.  The intercepts,
 * Memory views, Remaps and page access restrictions are the previous boot's:
 * kept, a Remap with a stale int3 or an intercept nobody handles would break
 * the new boot.  Each EMT clears its own vCPU (a parked one returns
 * VINF_EM_RESET from the rendezvous and stops waiting); EMT(0) then removes the
 * VM-wide state before PGM resets the RAM, and has the server thread send
 * VMI_MSG_VM_RESET and disconnect, which undoes the rest like any disconnect
 * (the pause, the Hidden page allocations, Memory views enabled).
 *
 * @param   pVM     The cross context VM structure.
 * @param   pVCpu   The cross context virtual CPU structure of the calling EMT.
 */
VMMR3_INT_DECL(void) VMIR3Reset(PVM pVM, PVMCPU pVCpu)
{
    PVMIR3 const pThis = (PVMIR3)pVM->pUVM->vm.s.pvVMI;
    if (!pThis || !pThis->fHandshaked)
        return;
    vmiR3ClearOnEmt(pVM, pThis);
    if (pVCpu->idCpu != 0)
        return;
#ifdef VBOX_VMM_TARGET_X86
    /* The other EMTs wait in the rendezvous, as for the page access request itself. */
    VMIR3PAGEACCESSSET Req = { VMI_MEMORY_VIEW_DEFAULT, NIL_RTGCPHYS, VMI_PAGE_ACCESS_RWX, VINF_SUCCESS };
    vmiR3PageAccessSetRendezvous(pVM, pVCpu, &Req);
#endif
    RTSemFastMutexRequest(pThis->hMtxEvents);
    pThis->cEvents    = 0; /* Events of vCPUs the reset released. */
    pThis->iEventRead = pThis->iEventWrite;
    pThis->fReset     = true;
    RTSemFastMutexRelease(pThis->hMtxEvents);
    vmiR3Wakeup(pThis);
    LogRel(("VMI: VM reset, ending the client's session\n"));
}


/**
 * Whether a client is connected, for refusing to save the VM state: the
 * session's state is not part of it.
 */
VMMR3_INT_DECL(bool) VMIR3IsClientConnected(PUVM pUVM)
{
    PVMIR3 const pThis = (PVMIR3)pUVM->vm.s.pvVMI;
    return pThis && pThis->fdClient >= 0;
}


/**
 * Reports a VBoxVMI event and parks the calling EMT until the client replies.
 *
 * Called by EM's debug loop on the event's EMT.  The parked EMT still serves
 * its own requests and VM-wide rendezvous (pause and resume included, the vCPU
 * staying parked), until the reply, the end of the session or VM termination,
 * and until the VM runs again if it was suspended meanwhile.
 *
 * @returns Strict VBox status code for EM: VINF_EM_RESCHEDULE to continue,
 *          VINF_EM_DBG_STEPPED after a CR or MSR write or an emulation reply
 *          executed while single stepping, or the status ending the park
 *          (VINF_EM_OFF, VINF_EM_RESET, VINF_EM_TERMINATE, failure).
 * @param   pVM     The cross context VM structure.
 * @param   pVCpu   The cross context virtual CPU structure of the calling EMT.
 * @param   uKind   The event kind, VMI_INTERCEPT_XXX.  For CR and MSR writes the
 *                  VM-exit handler left the register and new value in
 *                  HMCPU::Vmi; the write executes here after the reply.  For
 *                  page accesses PGMPhysVmiCheckAccess left the access in
 *                  PGMCPU::Vmi; the instruction re-executes after the reply,
 *                  unless an emulation reply ran it.
 */
VMMR3_INT_DECL(VBOXSTRICTRC) VMIR3DebugEvent(PVM pVM, PVMCPU pVCpu, uint32_t uKind)
{
#ifdef VBOX_VMM_TARGET_X86
    uint8_t const fHitAccess = pVCpu->pgm.s.Vmi.fHitAccess;
    pVCpu->pgm.s.Vmi.fHitAccess = 0;
#endif
    PVMIR3 pThis = (PVMIR3)pVM->pUVM->vm.s.pvVMI;
    if (!pThis || !pThis->fHandshaked)
        return VINF_EM_RESCHEDULE; /* A pending write or access re-executes, its intercept is cleared already. */
#ifdef VBOX_VMM_TARGET_X86
    /* Cleared after the VM-exit, before EM got here: re-execute too.  At a disconnect fHandshaked is
       still set then, and the vCPU would park for a reply that never comes. */
    if (!vmiR3IsIntercepted(pVCpu, uKind, pVCpu->hm.s.Vmi.uHitReg))
        return VINF_EM_RESCHEDULE;
#endif

    VMIEVENT Event;
    RT_ZERO(Event);
    Event.idCpu = pVCpu->idCpu;
    Event.idView = pVCpu->pgm.s.Vmi.idView;
    Event.uKind = uKind;
#ifdef VBOX_VMM_TARGET_X86
    if (uKind == VMI_INTERCEPT_CPUID)
    {
        Event.uReg = pVCpu->cpum.GstCtx.eax;
        Event.uOld = pVCpu->cpum.GstCtx.ecx;
        Event.cbInstr = pVCpu->hm.s.Vmi.cbHitInstr;
        Assert(Event.cbInstr >= 2 && Event.cbInstr <= 15);
        PVMIR3CPU const pCpu = &pThis->paCpus[pVCpu->idCpu];
        pCpu->uCpuidRip = pVCpu->cpum.GstCtx.rip;
        VBOXSTRICTRC const rcCpuid = IEMExecDecodedCpuid(pVCpu, (uint8_t)Event.cbInstr);
        if (rcCpuid == VINF_IEM_RAISED_XCPT)
        {
            ASMAtomicUoOrU64(&pVCpu->hm.s.fCtxChanged, HM_CHANGED_RAISED_XCPT_MASK);
            return VINF_EM_RESCHEDULE;
        }
        if (rcCpuid != VINF_SUCCESS)
            return rcCpuid;
        pCpu->uCpuidNextRip = pVCpu->cpum.GstCtx.rip;
        pVCpu->cpum.GstCtx.rip = pCpu->uCpuidRip;
        ASMAtomicUoOrU64(&pVCpu->hm.s.fCtxChanged, HM_CHANGED_GUEST_RIP | HM_CHANGED_GUEST_RFLAGS);
    }
    else if (uKind == VMI_INTERCEPT_DEBUG)
    {
        Event.uReg = (uint32_t)pVCpu->cpum.GstCtx.dr[6];
    }
#endif
    bool const fWrite = uKind == VMI_INTERCEPT_CR_WRITE || uKind == VMI_INTERCEPT_MSR_WRITE;
    int rc = VINF_SUCCESS;
    if (fWrite)
    {
#ifdef VBOX_VMM_TARGET_X86
        Event.uReg = pVCpu->hm.s.Vmi.uHitReg;
        Event.uNew = pVCpu->hm.s.Vmi.uHitNew;
        if (uKind == VMI_INTERCEPT_MSR_WRITE)
            Event.uOld = vmiR3QueryMsr(pVCpu, Event.uReg);
        else
            Event.uOld = Event.uReg == 0 ? CPUMGetGuestCR0(pVCpu)
                       : Event.uReg == 3 ? CPUMGetGuestCR3(pVCpu) : CPUMGetGuestCR4(pVCpu);
#endif
    }
#ifdef VBOX_VMM_TARGET_X86
    else if (uKind == VMI_INTERCEPT_PAGE_ACCESS)
    {
        Event.GCPhys = pVCpu->pgm.s.Vmi.GCPhysHit;
        Event.uReg   = fHitAccess;
        Event.GCPtr  = pVCpu->pgm.s.Vmi.GCPtrHit;
    }
#endif
    else if (uKind != VMI_INTERCEPT_CPUID && uKind != VMI_INTERCEPT_DEBUG)
    {
        /* An unmapped RIP (a step onto a page not faulted in yet) is reported, not fatal to EM. */
        rc = PGMPhysGCPtr2GCPhys(pVCpu, CPUMGetGuestFlatPC(pVCpu), &Event.GCPhys);
        if (RT_FAILURE(rc))
            Event.GCPhys = NIL_RTGCPHYS;
    }
    if (uKind == VMI_INTERCEPT_BREAKPOINT)
        /* DBGF leaves RIP at the one-byte int3.  Reading through PGM would see the Default-view
           instruction when an Active Memory view remaps that page. */
        Event.cbInstr = 1;
#ifdef VBOX_VMM_TARGET_X86
    /* Protocol v10+: include registers in the event */
    CPUM_IMPORT_EXTRN_RET(pVCpu, CPUMCTX_EXTRN_ALL);
    rc = vmiR3RegsReadOnEmt(pVM, &Event.Regs);
    if (RT_FAILURE(rc))
        return rc;
#else
    RT_ZERO(Event.Regs);
#endif

    uint32_t const idCpu = pVCpu->idCpu;
    pThis->paCpus[idCpu].uKind = uKind;
    pThis->paCpus[idCpu].cbInstr = Event.cbInstr;
    pThis->paCpus[idCpu].fReinject = false;
    pThis->paCpus[idCpu].fInjectedPf = false;
    pThis->paCpus[idCpu].fEmulated = false;
    pThis->paCpus[idCpu].fParked = true;
    RTSemFastMutexRequest(pThis->hMtxEvents);
    Assert(pThis->cEvents < pVM->cCpus);
    pThis->paEvents[pThis->iEventWrite] = Event;
    pThis->iEventWrite = (pThis->iEventWrite + 1) % pVM->cCpus;
    pThis->cEvents++;
    RTSemFastMutexRelease(pThis->hMtxEvents);
    vmiR3Wakeup(pThis);

    /* Suspended meanwhile, live save or snapshot included: wait for the resume, the write
       must not execute while the VM is paused.  Returning VINF_EM_SUSPEND to the debug loop
       instead would lose against a resume EM serves before acting on it (emR3ForcedActions
       keeps the lower status), leaving the EMT outside EM while the VM runs. */
    while (   pThis->paCpus[idCpu].fParked
           || (VMR3GetState(pVM) >= VMSTATE_SUSPENDED && VMR3GetState(pVM) <= VMSTATE_SUSPENDED_EXT_LS))
    {
        rc = vmiR3ServeEmt(pVM, pVCpu);
        if (rc != VINF_SUCCESS)
        {
            pThis->paCpus[idCpu].fParked = false;
            return rc;
        }
    }

    if (pThis->paCpus[idCpu].fReinject && uKind == VMI_INTERCEPT_BREAKPOINT)
    {
        rc = TRPMAssertTrap(pVCpu, X86_XCPT_BP, TRPM_SOFTWARE_INT);
        if (RT_FAILURE(rc))
            return rc;
        TRPMSetInstrLength(pVCpu, (uint8_t)pThis->paCpus[idCpu].cbInstr);
    }

    if (pThis->paCpus[idCpu].fReinject && uKind == VMI_INTERCEPT_DEBUG)
    {
#ifdef VBOX_VMM_TARGET_X86
        /* Reinject #DB preserving the exit interruption type (INT1/ICEBP vs hardware #DB). */
        uint32_t const uIntType = VMX_ENTRY_INT_INFO_TYPE(pVCpu->hm.s.Vmi.uDbExitIntInfo);
        Assert(VMX_ENTRY_INT_INFO_VECTOR(pVCpu->hm.s.Vmi.uDbExitIntInfo) == X86_XCPT_DB);
        /* Restore the original DR6 from the VM exit so Linux's exc_debug doesn't ignore it. */
        pVCpu->cpum.GstCtx.dr[6] &= ~X86_DR6_B_MASK;
        pVCpu->cpum.GstCtx.dr[6] |= pVCpu->hm.s.Vmi.uDbExitDR6;
        rc = TRPMAssertTrap(pVCpu, X86_XCPT_DB,
                           uIntType == VMX_EXIT_INT_INFO_TYPE_PRIV_SW_XCPT ? TRPM_SOFTWARE_INT : TRPM_TRAP);
        if (RT_FAILURE(rc))
            return rc;
        if (uIntType == VMX_EXIT_INT_INFO_TYPE_PRIV_SW_XCPT)
        {
            TRPMSetTrapDueToIcebp(pVCpu);
            TRPMSetInstrLength(pVCpu, (uint8_t)pVCpu->hm.s.Vmi.cbDbInstr); /* INT1/ICEBP */
        }
#else
        RT_NOREF(uKind);
#endif
    }

#ifdef VBOX_VMM_TARGET_X86
    if (pThis->paCpus[idCpu].fEmulated)
    {
        /* An emulation reply ran the instruction on this EMT already (vmiR3ReplyOnEmt), also while paused. */
        VBOXSTRICTRC const rcStrict = pThis->paCpus[idCpu].rcEmulated;
        if (   rcStrict >= VINF_EM_FIRST
            && rcStrict <= VINF_EM_LAST
            && rcStrict != VINF_EM_RESCHEDULE /* == VINF_IEM_RAISED_XCPT, the guest got its exception */)
            return rcStrict;
        if (pVCpu->dbgf.s.fVmiSingleStep)
            return VINF_EM_DBG_STEPPED;
    }

    if (uKind == VMI_INTERCEPT_CPUID)
    {
        PVMIR3CPU const pCpu = &pThis->paCpus[idCpu];
        if (!pCpu->fInjectedPf && pVCpu->cpum.GstCtx.rip == pCpu->uCpuidRip)
        {
            pVCpu->cpum.GstCtx.rip = pCpu->uCpuidNextRip;
            ASMAtomicUoOrU64(&pVCpu->hm.s.fCtxChanged, HM_CHANGED_GUEST_RIP);
        }
        if (pVCpu->dbgf.s.fVmiSingleStep && !pCpu->fInjectedPf)
            return VINF_EM_DBG_STEPPED;
    }
    if (fWrite && !pThis->paCpus[idCpu].fInjectedPf)
    {
        /* Execute the write here: back in VT-x it would exit again.  The client may have changed its source register. */
        IEMTlbInvalidateAll(pVCpu);
        VBOXSTRICTRC rcStrict = IEMExecOne(pVCpu);
        if (rcStrict == VERR_IEM_INSTR_NOT_IMPLEMENTED || rcStrict == VERR_IEM_ASPECT_NOT_IMPLEMENTED)
        {
            /* Let VT-x execute this write once if IEM cannot handle it. */
            pVCpu->hm.s.Vmi.uSkipRip  = pVCpu->cpum.GstCtx.rip;
            pVCpu->hm.s.Vmi.uSkipKind = Event.uKind;
            pVCpu->hm.s.Vmi.uSkipReg  = Event.uReg;
            pVCpu->hm.s.Vmi.fSkipHit  = true;
            return VINF_EM_RESCHEDULE;
        }
        if (   RT_FAILURE(rcStrict)
            || (   rcStrict >= VINF_EM_FIRST
                && rcStrict <= VINF_EM_LAST
                && rcStrict != VINF_EM_RESCHEDULE /* == VINF_IEM_RAISED_XCPT, the guest got its #GP */))
            return rcStrict;
        /* Other informational statuses (PGM syncs) come with force flags HM handles. */
        return (pVCpu->dbgf.s.fVmiSingleStep || pVCpu->dbgf.s.fVmiFastStep)
             ? VINF_EM_DBG_STEPPED : VINF_EM_RESCHEDULE;
    }

#endif /* VBOX_VMM_TARGET_X86 */
    return VINF_EM_RESCHEDULE;
}


/** Sets or clears one intercept; CPU-local changes run on its EMT. */
static bool vmiR3HandleIntercept(PVMIR3 pThis, VMIMSGHDR const *pHdr, size_t cbBody)
{
    VMIINTERCEPT Req;
    int rc = cbBody == sizeof(Req) ? VINF_SUCCESS : VERR_INVALID_PARAMETER;
    if (RT_SUCCESS(rc))
    {
        memcpy(&Req, (uint8_t const *)pHdr + sizeof(*pHdr), sizeof(Req));
        if (Req.u32Reserved)
            rc = VERR_INVALID_PARAMETER;
        else if (Req.idCpu >= pThis->pUVM->cCpus)
            rc = VERR_INVALID_CPU_ID;
        else if (   (   Req.uKind == VMI_INTERCEPT_BREAKPOINT
                     || Req.uKind == VMI_INTERCEPT_SINGLESTEP
                     || Req.uKind == VMI_INTERCEPT_PAGE_ACCESS
                     || Req.uKind == VMI_INTERCEPT_CPUID
                     || Req.uKind == VMI_INTERCEPT_DEBUG)
                 && Req.uReg)
            rc = VERR_INVALID_PARAMETER;
        else if (   Req.uKind < VMI_INTERCEPT_BREAKPOINT
                 || Req.uKind > VMI_INTERCEPT_DEBUG
                 || (Req.uKind == VMI_INTERCEPT_CR_WRITE && Req.uReg != 0 && Req.uReg != 3 && Req.uReg != 4))
            rc = VERR_NOT_SUPPORTED;
#ifdef VBOX_VMM_TARGET_X86
        else
            rc = VMR3ReqCallWaitU(pThis->pUVM, Req.idCpu, (PFNRT)vmiR3InterceptOnEmt, 4,
                                  pThis->pUVM->pVM, Req.uKind, Req.uReg, pHdr->uType == VMI_MSG_INTERCEPT_SET);
#else
        else
            rc = VERR_NOT_SUPPORTED;
#endif
    }
    return RT_SUCCESS(vmiR3Send(pThis->fdClient, pHdr->idReq, pHdr->uType, VMI_MSG_F_REPLY, rc, NULL, 0));
}


#ifdef VBOX_VMM_TARGET_X86
/** Switches one EMT to a Memory view. */
static DECLCALLBACK(VBOXSTRICTRC) vmiR3SwitchViewOnEmt(PVM pVM, PVMCPU pVCpu, void *pvUser)
{
    uint16_t const idView = (uint16_t)(uintptr_t)pvUser;
#ifndef VBOX_WITH_ONLY_PGM_NEM_MODE
    int rc = pgmVmiSwitchEptView(pVCpu, idView, pVCpu->pgm.s.Vmi.fIntercept);
    if (RT_SUCCESS(rc))
        ASMAtomicUoOrU64(&pVCpu->hm.s.fCtxChanged, HM_CHANGED_GUEST_CR3);
    RT_NOREF(pVM);
    return rc;
#else
    RT_NOREF(pVM);
    pVCpu->pgm.s.Vmi.idView = idView;
    return VINF_SUCCESS;
#endif
}


typedef struct VMIR3CLEARVIEW
{
    PVM      pVM;
    uint16_t idView;
} VMIR3CLEARVIEW;

/** Clears one view's state from a sparse page. */
static DECLCALLBACK(int) vmiR3ClearViewPage(PAVLGCPHYSNODECORE pNode, void *pvUser)
{
    PPGMVMIPAGE pVmiPage = (PPGMVMIPAGE)pNode;
    VMIR3CLEARVIEW *pClear = (VMIR3CLEARVIEW *)pvUser;
    if (pVmiPage->afDenied[pClear->idView])
    {
        pVmiPage->afDenied[pClear->idView] = 0;
        pClear->pVM->pgm.s.cVmiRestrictedPages--;
        ASMAtomicDecU32(&pClear->pVM->dbgf.s.cVmiIntercepts);
    }
    pVmiPage->aidRemap[pClear->idView] = VMI_REMAP_RESTORE_PAGE;
    PPGMVMIPAGEHASH pEntry = pgmVmiHashLookup(pClear->pVM, pVmiPage->Core.Key, false);
    if (pEntry)
    {
        pEntry->afDenied[pClear->idView] = 0;
        pEntry->aidRemap[pClear->idView] = VMI_REMAP_RESTORE_PAGE;
    }
    return VINF_SUCCESS;
}

/** Clears one Memory view and stale translations in a rendezvous. */
static DECLCALLBACK(VBOXSTRICTRC) vmiR3ClearViewRendezvous(PVM pVM, PVMCPU pVCpu, void *pvUser)
{
    VMIR3CLEARVIEW Clear = { pVM, (uint16_t)(uintptr_t)pvUser };
    PGM_LOCK_VOID(pVM);
    RTAvlGCPhysDoWithAll(&pVM->pgm.s.VmiPages, true, vmiR3ClearViewPage, &Clear);
    pVM->pgm.s.cVmiPoolClears++;
    /* TODO #14: Optimize view destroy flush */
    pgmR3PoolClearAllRendezvous(pVM, pVCpu, NULL);
    PGM_INVL_ALL_VCPU_TLBS(pVM);
    IEMTlbInvalidateAllPhysicalAllCpus(pVM, pVCpu->idCpu, IEMTLBPHYSFLUSHREASON_MISC);
    PGM_UNLOCK(pVM);
    return VINF_SUCCESS;
}

typedef struct VMIR3REMAPREQ
{
    VMIREMAP Req;
    int      rc;
} VMIR3REMAPREQ;

/** Changes one Remap and drops stale translations in a rendezvous. */
static DECLCALLBACK(VBOXSTRICTRC) vmiR3RemapRendezvous(PVM pVM, PVMCPU pVCpu, void *pvUser)
{
    VMIR3REMAPREQ *pRemap = (VMIR3REMAPREQ *)pvUser;
    RTGCPHYS const GCPhys = pRemap->Req.idPage * GUEST_PAGE_SIZE;
    PGM_LOCK_VOID(pVM);
    PPGMPAGE pPageSrc = NULL;
    PPGMPAGE pPageOldTarget = NULL;
    pRemap->rc = vmiR3PageAccessLookup(pVM, GCPhys, &pPageSrc);
    if (RT_SUCCESS(pRemap->rc) && pRemap->Req.idTargetPage != VMI_REMAP_RESTORE_PAGE)
    {
        PPGMPAGE pPageNewTarget;
        pRemap->rc = vmiR3PageAccessLookup(pVM, pRemap->Req.idTargetPage * GUEST_PAGE_SIZE, &pPageNewTarget);
    }
    if (RT_SUCCESS(pRemap->rc))
    {
        PPGMVMIPAGE pVmiPage;
        pRemap->rc = vmiR3GetViewPage(pVM, GCPhys,
                                      pRemap->Req.idTargetPage != VMI_REMAP_RESTORE_PAGE, &pVmiPage);
        uint16_t const idView = pRemap->Req.idView;
        /* Like Xen's change_gfn, applying or restoring a Remap also lifts the page's restriction in the view. */
        if (RT_SUCCESS(pRemap->rc) && pVmiPage
            && (pVmiPage->aidRemap[idView] != pRemap->Req.idTargetPage || pVmiPage->afDenied[idView]))
        {
            uint64_t const idOldTarget = pVmiPage->aidRemap[idView];
            pVmiPage->aidRemap[idView] = pRemap->Req.idTargetPage;
            if (pVmiPage->afDenied[idView])
            {
                pVmiPage->afDenied[idView] = 0;
                pVM->pgm.s.cVmiRestrictedPages--;
                ASMAtomicDecU32(&pVM->dbgf.s.cVmiIntercepts);
            }
            PPGMVMIPAGEHASH pEntry = pgmVmiHashLookup(pVM, pVmiPage->Core.Key, false);
            if (pEntry)
            {
                pEntry->aidRemap[idView] = pRemap->Req.idTargetPage;
                pEntry->afDenied[idView] = 0;
            }
            /* Step 2: Targeted flush on source page and old target page */
            bool fFlushTLBs = false;
            if (idOldTarget != VMI_REMAP_RESTORE_PAGE)
            {
                int rc2 = vmiR3PageAccessLookup(pVM, idOldTarget * GUEST_PAGE_SIZE, &pPageOldTarget);
                if (RT_SUCCESS(rc2))
                {
#ifndef VBOX_WITH_ONLY_PGM_NEM_MODE
                    rc2 = pgmPoolTrackUpdateGCPhys(pVM, idOldTarget * GUEST_PAGE_SIZE, pPageOldTarget,
                                                   true /* fFlushPTEs */, &fFlushTLBs);
                    if (RT_FAILURE(rc2))
                        LogRel(("VMI: pgmPoolTrackUpdateGCPhys failed for old remap target GCPhys=%RGp: %Rrc\n",
                                idOldTarget * GUEST_PAGE_SIZE, rc2));
#endif
                }
            }
#ifndef VBOX_WITH_ONLY_PGM_NEM_MODE
            int rc2 = pgmPoolTrackUpdateGCPhys(pVM, GCPhys, pPageSrc,
                                               true /* fFlushPTEs */, &fFlushTLBs);
            if (RT_FAILURE(rc2))
                LogRel(("VMI: pgmPoolTrackUpdateGCPhys failed for remap source GCPhys=%RGp: %Rrc\n", GCPhys, rc2));
#endif
            if (fFlushTLBs)
                PGM_INVL_ALL_VCPU_TLBS(pVM);
            IEMTlbInvalidateAllPhysicalAllCpus(pVM, pVCpu->idCpu, IEMTLBPHYSFLUSHREASON_MISC);
        }
    }
    PGM_UNLOCK(pVM);
    return VINF_SUCCESS;
}

/** Handles Memory-view lifecycle and Remap requests. */
static bool vmiR3HandleMemoryView(PVMIR3 pThis, VMIMSGHDR const *pHdr, size_t cbBody)
{
    PVM const pVM = pThis->pUVM->pVM;
    int rc = HMR3IsVmxEnabled(pThis->pUVM) && HMR3IsNestedPagingActive(pThis->pUVM)
           ? VINF_SUCCESS : VERR_NOT_SUPPORTED;
    uint16_t idReply = 0;
    if (RT_SUCCESS(rc) && pHdr->uType == VMI_MSG_MEMORY_VIEWS)
    {
        uint32_t fEnable = 0;
        if (cbBody != sizeof(fEnable))
            rc = VERR_INVALID_PARAMETER;
        else
        {
            memcpy(&fEnable, (uint8_t const *)pHdr + sizeof(*pHdr), sizeof(fEnable));
            if (fEnable > 1)
                rc = VERR_INVALID_PARAMETER;
            else if (fEnable && !pVM->pgm.s.bmVmiViews)
            {
                if (pVM->dbgf.s.fAttached)
                    rc = VERR_DBGF_ALREADY_ATTACHED;
                else
                {
                    /* The page hash table must be mapped in ring-0 too: ring-0 never touches ring-3 heap. */
                    if (!pVM->pgm.s.paVmiPageHashR3)
                    {
                        void    *pvR3 = NULL;
                        RTR0PTR  pvR0 = NIL_RTR0PTR;
                        rc = SUPR3PageAllocEx(RT_ALIGN_32(PGM_VMI_HASH_TABLE_SIZE * sizeof(PGMVMIPAGEHASH), HOST_PAGE_SIZE)
                                              >> HOST_PAGE_SHIFT, 0 /*fFlags*/, &pvR3, &pvR0, NULL /*paPages*/);
                        if (RT_SUCCESS(rc))
                        {
                            pVM->pgm.s.paVmiPageHashR3 = (PPGMVMIPAGEHASH)pvR3;
                            vmiR3ClearPageHash(pVM);
                            pVM->pgm.s.paVmiPageHashR0 = (R0PTRTYPE(PPGMVMIPAGEHASH))pvR0;
                        }
                    }
                    if (RT_SUCCESS(rc))
                    {
                        pVM->pgm.s.bmVmiViews = RT_BIT_32(VMI_MEMORY_VIEW_DEFAULT);
                        ASMAtomicIncU32(&pVM->dbgf.s.cVmiIntercepts);
                    }
                }
            }
            else if (!fEnable && pVM->pgm.s.bmVmiViews)
            {
                rc = VMMR3EmtRendezvous(pVM, VMMEMTRENDEZVOUS_FLAGS_TYPE_ONE_BY_ONE,
                                        vmiR3SwitchViewOnEmt, (void *)(uintptr_t)VMI_MEMORY_VIEW_DEFAULT);
                if (RT_SUCCESS(rc))
                {
                    VMIR3PAGEACCESSSET Req = {
                        VMI_MEMORY_VIEW_DEFAULT, NIL_RTGCPHYS, VMI_PAGE_ACCESS_RWX, VINF_SUCCESS
                    };
                    rc = VMMR3EmtRendezvous(pVM, VMMEMTRENDEZVOUS_FLAGS_TYPE_ONCE,
                                            vmiR3PageAccessSetRendezvous, &Req);
                    if (RT_SUCCESS(rc))
                    {
                        pVM->pgm.s.bmVmiViews = 0;
                        ASMAtomicDecU32(&pVM->dbgf.s.cVmiIntercepts);
                    }
                }
            }
        }
    }
    else if (RT_SUCCESS(rc) && !pVM->pgm.s.bmVmiViews)
        rc = VERR_INVALID_STATE;
    else if (RT_SUCCESS(rc) && pHdr->uType == VMI_MSG_MEMORY_VIEW_CREATE)
    {
        if (cbBody)
            rc = VERR_INVALID_PARAMETER;
        else
        {
            for (idReply = 1; idReply < VMI_MEMORY_VIEW_MAX; idReply++)
                if (!(pVM->pgm.s.bmVmiViews & RT_BIT_32(idReply)))
                    break;
            if (idReply == VMI_MEMORY_VIEW_MAX)
                rc = VERR_OUT_OF_RESOURCES;
            else
                pVM->pgm.s.bmVmiViews |= RT_BIT_32(idReply);
        }
    }
    else if (RT_SUCCESS(rc) && pHdr->uType == VMI_MSG_MEMORY_VIEW_REMAP)
    {
        VMIR3REMAPREQ Remap;
        if (cbBody != sizeof(Remap.Req))
            rc = VERR_INVALID_PARAMETER;
        else
        {
            memcpy(&Remap.Req, (uint8_t const *)pHdr + sizeof(*pHdr), sizeof(Remap.Req));
            if (   Remap.Req.u16Reserved || Remap.Req.u32Reserved
                || Remap.Req.idView == VMI_MEMORY_VIEW_DEFAULT
                || Remap.Req.idView >= VMI_MEMORY_VIEW_MAX
                || !(pVM->pgm.s.bmVmiViews & RT_BIT_32(Remap.Req.idView))
                || Remap.Req.idPage > (UINT64_MAX >> GUEST_PAGE_SHIFT)
                || (Remap.Req.idTargetPage != VMI_REMAP_RESTORE_PAGE
                    && Remap.Req.idTargetPage > (UINT64_MAX >> GUEST_PAGE_SHIFT)))
                rc = VERR_INVALID_PARAMETER;
            else if (   Remap.Req.idTargetPage != VMI_REMAP_RESTORE_PAGE
                     && pVM->pgm.s.cVmiHiddenPages
                     && Remap.Req.idTargetPage - (pVM->pgm.s.GCPhysVmiHidden >> GUEST_PAGE_SHIFT)
                        < pVM->pgm.s.cVmiHiddenPages
                     && !pThis->pbHiddenAllocated[  Remap.Req.idTargetPage
                                                  - (pVM->pgm.s.GCPhysVmiHidden >> GUEST_PAGE_SHIFT)])
                rc = VERR_PGM_PHYS_PAGE_RESERVED; /* a Hidden page the client hasn't allocated */
            else
            {
                Remap.rc = VINF_SUCCESS;
                rc = VMMR3EmtRendezvous(pVM, VMMEMTRENDEZVOUS_FLAGS_TYPE_ONCE,
                                        vmiR3RemapRendezvous, &Remap);
                if (RT_SUCCESS(rc))
                    rc = Remap.rc;
            }
        }
    }
    else if (RT_SUCCESS(rc))
    {
        VMIVIEWREQ Req;
        if (cbBody != sizeof(Req))
            rc = VERR_INVALID_PARAMETER;
        else
        {
            memcpy(&Req, (uint8_t const *)pHdr + sizeof(*pHdr), sizeof(Req));
            if (Req.u16Reserved || Req.u32Reserved || Req.idView >= VMI_MEMORY_VIEW_MAX
                || !(pVM->pgm.s.bmVmiViews & RT_BIT_32(Req.idView)))
                rc = VERR_INVALID_PARAMETER;
            else if (pHdr->uType == VMI_MSG_MEMORY_VIEW_SWITCH)
                rc = VMMR3EmtRendezvous(pVM, VMMEMTRENDEZVOUS_FLAGS_TYPE_ONE_BY_ONE,
                                        vmiR3SwitchViewOnEmt, (void *)(uintptr_t)Req.idView);
            else if (Req.idView == VMI_MEMORY_VIEW_DEFAULT)
                rc = VERR_INVALID_PARAMETER;
            else
            {
                for (uint32_t idCpu = 0; idCpu < pVM->cCpus; idCpu++)
                    if (   VMMGetCpuById(pVM, idCpu)->pgm.s.Vmi.idView == Req.idView
                        || (VMMGetCpuById(pVM, idCpu)->dbgf.s.fVmiFastStep
                            && VMMGetCpuById(pVM, idCpu)->dbgf.s.idVmiFastStepNextView == Req.idView))
                    {
                        rc = VERR_INVALID_STATE;
                        break;
                    }
                if (RT_SUCCESS(rc))
                    rc = VMMR3EmtRendezvous(pVM, VMMEMTRENDEZVOUS_FLAGS_TYPE_ONCE,
                                            vmiR3ClearViewRendezvous, (void *)(uintptr_t)Req.idView);
                if (RT_SUCCESS(rc))
                    pVM->pgm.s.bmVmiViews &= ~RT_BIT_32(Req.idView);
            }
        }
    }
    if (RT_SUCCESS(rc))
        rc = VINF_SUCCESS;
    return RT_SUCCESS(vmiR3Send(pThis->fdClient, pHdr->idReq, pHdr->uType, VMI_MSG_F_REPLY, rc,
                                &idReply, RT_SUCCESS(rc) && pHdr->uType == VMI_MSG_MEMORY_VIEW_CREATE
                                          ? sizeof(idReply) : 0));
}
#endif

/** Handles Hidden-page allocation and release. */
static bool vmiR3HandleHiddenPage(PVMIR3 pThis, VMIMSGHDR const *pHdr, size_t cbBody)
{
    PVM const pVM = pThis->pUVM->pVM;
    uint64_t idPage = 0;
    int rc = VINF_SUCCESS;
    if (pHdr->uType == VMI_MSG_HIDDEN_PAGE_ALLOC)
    {
        if (cbBody)
            rc = VERR_INVALID_PARAMETER;
        else
        {
            uint32_t iPage = 0;
            while (iPage < pVM->pgm.s.cVmiHiddenPages && pThis->pbHiddenAllocated[iPage])
                iPage++;
            if (iPage == pVM->pgm.s.cVmiHiddenPages)
                rc = VERR_OUT_OF_RESOURCES;
            else
            {
                pThis->pbHiddenAllocated[iPage] = 1;
                idPage = (pVM->pgm.s.GCPhysVmiHidden >> GUEST_PAGE_SHIFT) + iPage;
            }
        }
    }
    else if (cbBody != sizeof(idPage))
        rc = VERR_INVALID_PARAMETER;
    else
    {
        memcpy(&idPage, (uint8_t const *)pHdr + sizeof(*pHdr), sizeof(idPage));
        uint64_t const idFirst = pVM->pgm.s.GCPhysVmiHidden >> GUEST_PAGE_SHIFT;
        if (idPage < idFirst || idPage - idFirst >= pVM->pgm.s.cVmiHiddenPages
            || !pThis->pbHiddenAllocated[idPage - idFirst])
            rc = VERR_INVALID_PARAMETER;
        else
            pThis->pbHiddenAllocated[idPage - idFirst] = 0;
    }
    if (RT_SUCCESS(rc))
        rc = VINF_SUCCESS;
    return RT_SUCCESS(vmiR3Send(pThis->fdClient, pHdr->idReq, pHdr->uType, VMI_MSG_F_REPLY, rc, &idPage,
                                RT_SUCCESS(rc) && pHdr->uType == VMI_MSG_HIDDEN_PAGE_ALLOC ? sizeof(idPage) : 0));
}

/**
 * Sets (in an EMT rendezvous) or gets the page access restriction of a page.
 */
static bool vmiR3HandlePageAccess(PVMIR3 pThis, VMIMSGHDR const *pHdr, size_t cbBody)
{
    bool const    fSet = pHdr->uType == VMI_MSG_PAGE_ACCESS_SET;
    uint32_t      fAllowed = VMI_PAGE_ACCESS_RWX;
    VMIPAGEACCESS Req;
    int rc = cbBody == sizeof(Req) ? VINF_SUCCESS : VERR_INVALID_PARAMETER;
    if (RT_SUCCESS(rc))
    {
        memcpy(&Req, (uint8_t const *)pHdr + sizeof(*pHdr), sizeof(Req));
        if (   Req.u16Reserved
            || Req.u32Reserved1
            || Req.u32Reserved2
            || Req.idView >= VMI_MEMORY_VIEW_MAX
            || (Req.idView != VMI_MEMORY_VIEW_DEFAULT
                && !(pThis->pUVM->pVM->pgm.s.bmVmiViews & RT_BIT_32(Req.idView)))
            || (Req.fAccess & ~VMI_PAGE_ACCESS_RWX)
            || (fSet ? (Req.fAccess & (VMI_PAGE_ACCESS_R | VMI_PAGE_ACCESS_W)) == VMI_PAGE_ACCESS_W : Req.fAccess != 0))
            rc = VERR_INVALID_PARAMETER;
#ifdef VBOX_VMM_TARGET_X86
        else if (!HMR3IsVmxEnabled(pThis->pUVM) || !HMR3IsNestedPagingActive(pThis->pUVM))
            rc = VERR_NOT_SUPPORTED; /* The restrictions live in the EPT entries. */
        else if (   fSet
                 && Req.fAccess == VMI_PAGE_ACCESS_X
                 && !(pThis->pUVM->pVM->hm.s.ForR3.vmx.Msrs.u64EptVpidCaps & VMX_BF_EPT_VPID_CAP_EXEC_ONLY_MASK))
            rc = VERR_NOT_SUPPORTED;
        else if (fSet)
        {
            VMIR3PAGEACCESSSET Set = { Req.idView, Req.GCPhys, Req.fAccess, VINF_SUCCESS };
            rc = VMMR3EmtRendezvous(pThis->pUVM->pVM, VMMEMTRENDEZVOUS_FLAGS_TYPE_ONCE, vmiR3PageAccessSetRendezvous, &Set);
            if (RT_SUCCESS(rc))
                rc = Set.rc;
        }
        else
        {
            PVM const pVM = pThis->pUVM->pVM;
            PGM_LOCK_VOID(pVM);
            PPGMPAGE pPage;
            rc = vmiR3PageAccessLookup(pVM, Req.GCPhys, &pPage);
            if (RT_SUCCESS(rc))
                fAllowed = pgmVmiGetPageAccess(pVM, Req.idView, Req.GCPhys);
            PGM_UNLOCK(pVM);
        }
#else
        else
            rc = VERR_NOT_SUPPORTED;
#endif
    }
    if (RT_SUCCESS(rc))
        rc = VINF_SUCCESS;
    return RT_SUCCESS(vmiR3Send(pThis->fdClient, pHdr->idReq, pHdr->uType, VMI_MSG_F_REPLY, rc,
                                &fAllowed, RT_SUCCESS(rc) && !fSet ? sizeof(fAllowed) : 0));
}


/** Asserts a guest #PF on the parked vCPU's EMT without releasing it. */
static DECLCALLBACK(int) vmiR3InjectPageFaultOnEmt(PVM pVM, PVMIR3 pThis, VMIINJECTPAGEFAULT const *pReq)
{
    PVMCPU const pVCpu = VMMGetCpu(pVM);
    Assert(pVCpu->idCpu == pReq->idCpu);
    PVMIR3CPU const pCpu = &pThis->paCpus[pVCpu->idCpu];
    if (!pCpu->fParked || TRPMHasTrap(pVCpu))
        return VERR_INVALID_STATE;
    if (pCpu->uKind == VMI_INTERCEPT_CPUID)
        return VERR_NOT_SUPPORTED; /* CPUID already produced its outputs before the event. */
    int const rc = TRPMAssertXcptPF(pVCpu, pReq->GCPtr, pReq->uErrorCode);
    if (RT_SUCCESS(rc))
    {
        Assert(TRPMHasTrap(pVCpu) && pCpu->fParked);
        pCpu->fInjectedPf = true;
    }
    return rc;
}

/** Validates and routes a page-fault injection to the parked vCPU. */
static bool vmiR3HandleInjectPageFault(PVMIR3 pThis, VMIMSGHDR const *pHdr, size_t cbBody)
{
    VMIINJECTPAGEFAULT Req;
    int rc = VERR_INVALID_PARAMETER;
    if (cbBody == sizeof(Req))
    {
        memcpy(&Req, (uint8_t const *)pHdr + sizeof(*pHdr), sizeof(Req));
        if (Req.u32Reserved1 || Req.u32Reserved2)
            rc = VERR_INVALID_PARAMETER;
        else if (Req.idCpu >= pThis->pUVM->cCpus)
            rc = VERR_INVALID_CPU_ID;
        else
            rc = VMR3ReqCallWaitU(pThis->pUVM, Req.idCpu, (PFNRT)vmiR3InjectPageFaultOnEmt, 3,
                                  pThis->pUVM->pVM, pThis, &Req);
    }
    if (RT_SUCCESS(rc))
        rc = VINF_SUCCESS;
    return RT_SUCCESS(vmiR3Send(pThis->fdClient, pHdr->idReq, pHdr->uType, VMI_MSG_F_REPLY, rc, NULL, 0));
}

/** Validates the reply before handing it to its parked EMT. */
static bool vmiR3HandleEventReply(PVMIR3 pThis, VMIMSGHDR const *pHdr, size_t cbBody)
{
    VMIEVENTREPLY Req;
    int rc = cbBody >= sizeof(Req) ? VINF_SUCCESS : VERR_INVALID_PARAMETER;
    if (RT_SUCCESS(rc))
    {
        uint8_t const *pbData = (uint8_t const *)pHdr + sizeof(*pHdr) + sizeof(Req);
        memcpy(&Req, (uint8_t const *)pHdr + sizeof(*pHdr), sizeof(Req));
        if (   (!(Req.fFlags & VMI_EVENT_REPLY_F_FAST_STEP) && Req.idNextView)
            || (Req.fFlags & ~(VMI_EVENT_REPLY_F_REINJECT | VMI_EVENT_REPLY_F_FAST_STEP | VMI_EVENT_REPLY_F_UNRESTRICTED_STEP))
            || (   (Req.fFlags & VMI_EVENT_REPLY_F_UNRESTRICTED_STEP)
                && (Req.fFlags & (VMI_EVENT_REPLY_F_REINJECT | VMI_EVENT_REPLY_F_FAST_STEP)))
            || ((Req.fFlags & VMI_EVENT_REPLY_F_FAST_STEP)
                && (   Req.idView == VMI_MEMORY_VIEW_KEEP
                    || Req.idNextView >= VMI_MEMORY_VIEW_MAX
                    || (Req.idNextView != VMI_MEMORY_VIEW_DEFAULT
                        && !(pThis->pUVM->pVM->pgm.s.bmVmiViews & RT_BIT_32(Req.idNextView)))))
            || (   Req.idView != VMI_MEMORY_VIEW_KEEP
                && (   Req.idView >= VMI_MEMORY_VIEW_MAX
                    || (Req.idView != VMI_MEMORY_VIEW_DEFAULT
                        && !(pThis->pUVM->pVM->pgm.s.bmVmiViews & RT_BIT_32(Req.idView)))))
            || Req.cbData != cbBody - sizeof(Req)
            || Req.uAction > VMI_EVENT_REPLY_EMULATE_NOWRITE
            || ((Req.fFlags & (VMI_EVENT_REPLY_F_REINJECT | VMI_EVENT_REPLY_F_UNRESTRICTED_STEP)) && Req.uAction != VMI_EVENT_REPLY_CONTINUE)
            || (  Req.uAction == VMI_EVENT_REPLY_EMULATE || Req.uAction == VMI_EVENT_REPLY_EMULATE_NOWRITE ? Req.cbData != 0
                : Req.uAction == VMI_EVENT_REPLY_EMULATE_READ_DATA ? Req.cbData - 1 >= VMI_EVENT_REPLY_READ_DATA_MAX
                : Req.uAction == VMI_EVENT_REPLY_EMULATE_INSN ? Req.cbData != VMI_EVENT_REPLY_INSN_SIZE
                :                                                Req.cbData != 0))
            rc = VERR_INVALID_PARAMETER;
        else if (Req.idCpu >= pThis->pUVM->cCpus)
            rc = VERR_INVALID_CPU_ID;
        else
            rc = VMR3ReqCallWaitU(pThis->pUVM, Req.idCpu, (PFNRT)vmiR3ReplyOnEmt, 4,
                                  pThis->pUVM->pVM, pThis, &Req, pbData);
    }
    if (RT_SUCCESS(rc))
        rc = VINF_SUCCESS;
    return RT_SUCCESS(vmiR3Send(pThis->fdClient, pHdr->idReq, pHdr->uType, VMI_MSG_F_REPLY, rc, NULL, 0));
}


/**
 * Receives and handles one message from the client.
 *
 * @returns false if the client must be disconnected.
 */
static bool vmiR3HandleMsg(PVMIR3 pThis)
{
    /* MSG_TRUNC makes recv return the real size of an oversized message. */
    ssize_t cbMsg;
    do
        cbMsg = recv(pThis->fdClient, pThis->abMsg, sizeof(pThis->abMsg), MSG_TRUNC);
    while (cbMsg < 0 && errno == EINTR);
    if (cbMsg <= 0)
        return false; /* EOF or error */

    VMIMSGHDR Hdr;
    if (   (size_t)cbMsg > sizeof(pThis->abMsg)
        || (size_t)cbMsg < sizeof(Hdr))
    {
        LogRel(("VMI: Protocol error: message size %zd\n", cbMsg));
        return false;
    }
    memcpy(&Hdr, pThis->abMsg, sizeof(Hdr));
    if (   Hdr.cbMsg  != (size_t)cbMsg
        || Hdr.fFlags != 0
        || Hdr.rc     != 0)
    {
        LogRel(("VMI: Protocol error: bad request header (cbMsg=%#x/%#zx fFlags=%#x rc=%d)\n",
                Hdr.cbMsg, cbMsg, Hdr.fFlags, Hdr.rc));
        return false;
    }

    size_t const cbBody = (size_t)cbMsg - sizeof(Hdr);
    if (Hdr.uType == VMI_MSG_HELLO)
        return vmiR3HandleHello(pThis, (VMIMSGHDR const *)pThis->abMsg, cbBody);
    if (!pThis->fHandshaked)
    {
        vmiR3Send(pThis->fdClient, Hdr.idReq, Hdr.uType, VMI_MSG_F_REPLY, VERR_WRONG_ORDER, NULL, 0);
        return false;
    }
    switch (Hdr.uType)
    {
        case VMI_MSG_INTERCEPT_SET:
        case VMI_MSG_INTERCEPT_CLEAR:
            return vmiR3HandleIntercept(pThis, (VMIMSGHDR const *)pThis->abMsg, cbBody);
        case VMI_MSG_EVENT_REPLY:
            return vmiR3HandleEventReply(pThis, (VMIMSGHDR const *)pThis->abMsg, cbBody);
        case VMI_MSG_PAGE_ACCESS_SET:
        case VMI_MSG_PAGE_ACCESS_GET:
            return vmiR3HandlePageAccess(pThis, (VMIMSGHDR const *)pThis->abMsg, cbBody);
        case VMI_MSG_PHYS_READ:
            return vmiR3HandlePhysRead(pThis, (VMIMSGHDR const *)pThis->abMsg, cbBody);
        case VMI_MSG_PHYS_WRITE:
            return vmiR3HandlePhysWrite(pThis, (VMIMSGHDR const *)pThis->abMsg, cbBody);
        case VMI_MSG_RAM_RANGES:
            return vmiR3HandleRamRanges(pThis, (VMIMSGHDR const *)pThis->abMsg, cbBody);
        case VMI_MSG_PAUSE:
        case VMI_MSG_RESUME:
            return vmiR3HandlePauseResume(pThis, (VMIMSGHDR const *)pThis->abMsg, cbBody);
        case VMI_MSG_VCPU_COUNT:
            return vmiR3HandleVCpuCount(pThis, (VMIMSGHDR const *)pThis->abMsg, cbBody);
        case VMI_MSG_HIDDEN_PAGE_ALLOC:
        case VMI_MSG_HIDDEN_PAGE_FREE:
            return vmiR3HandleHiddenPage(pThis, (VMIMSGHDR const *)pThis->abMsg, cbBody);
        case VMI_MSG_INJECT_PAGE_FAULT:
            return vmiR3HandleInjectPageFault(pThis, (VMIMSGHDR const *)pThis->abMsg, cbBody);
#ifdef VBOX_VMM_TARGET_X86
        case VMI_MSG_MEMORY_VIEWS:
        case VMI_MSG_MEMORY_VIEW_CREATE:
        case VMI_MSG_MEMORY_VIEW_DESTROY:
        case VMI_MSG_MEMORY_VIEW_SWITCH:
        case VMI_MSG_MEMORY_VIEW_REMAP:
            return vmiR3HandleMemoryView(pThis, (VMIMSGHDR const *)pThis->abMsg, cbBody);
        case VMI_MSG_REGS_READ:
        case VMI_MSG_REGS_WRITE:
            return vmiR3HandleRegs(pThis, (VMIMSGHDR const *)pThis->abMsg, cbBody);
#endif
        default:
            break;
    }
    return RT_SUCCESS(vmiR3Send(pThis->fdClient, Hdr.idReq, Hdr.uType, VMI_MSG_F_REPLY, VERR_NOT_SUPPORTED, NULL, 0));
}


/** Only the server thread writes the socket, in event occurrence order.
 *  @returns false if the client must be disconnected: a send failed or the VM was reset. */
static bool vmiR3SendEvents(PVMIR3 pThis)
{
    for (;;)
    {
        VMIEVENT Event;
        RTSemFastMutexRequest(pThis->hMtxEvents);
        if (pThis->fReset)
        {
            RTSemFastMutexRelease(pThis->hMtxEvents);
            vmiR3Send(pThis->fdClient, 0, VMI_MSG_VM_RESET, 0, VINF_SUCCESS, NULL, 0);
            return false;
        }
        if (!pThis->cEvents)
        {
            RTSemFastMutexRelease(pThis->hMtxEvents);
            return true;
        }
        Event = pThis->paEvents[pThis->iEventRead];
        pThis->iEventRead = (pThis->iEventRead + 1) % pThis->pUVM->cCpus;
        pThis->cEvents--;
        RTSemFastMutexRelease(pThis->hMtxEvents);
        if (RT_FAILURE(vmiR3Send(pThis->fdClient, 0, VMI_MSG_EVENT, 0, VINF_SUCCESS, &Event, sizeof(Event))))
            return false;
    }
}


/**
 * @callback_method_impl{FNRTTHREAD, The VBoxVMI server thread.}
 */
static DECLCALLBACK(int) vmiR3Thread(RTTHREAD hThreadSelf, void *pvUser)
{
    RT_NOREF(hThreadSelf);
    PVMIR3 pThis = (PVMIR3)pvUser;

    for (;;)
    {
        int cMsTimeout = -1;
        bool fAccept = true;
        if (pThis->msAcceptResume)
        {
            uint64_t const msNow = RTTimeMilliTS();
            if (msNow < pThis->msAcceptResume)
            {
                fAccept    = false;
                cMsTimeout = (int)(pThis->msAcceptResume - msNow);
            }
            else
                pThis->msAcceptResume = 0;
        }
        if (pThis->fHold && RTTimeMilliTS() - pThis->msHoldStart >= VMI_HOLD_SUSPEND_MS)
            vmiR3HoldToSuspend(pThis);
        if (pThis->fHold)
        {
            uint64_t const msDue = pThis->msHoldStart + VMI_HOLD_SUSPEND_MS;
            uint64_t const msNow = RTTimeMilliTS();
            int const cMsHold = msNow < msDue ? (int)(msDue - msNow) : 0;
            if (cMsTimeout < 0 || cMsHold < cMsTimeout)
                cMsTimeout = cMsHold;
        }

        struct pollfd aFds[3];
        aFds[0].fd = pThis->afdWakeup[0];
        aFds[1].fd = fAccept ? pThis->fdListen : -1; /* poll ignores negative descriptors */
        aFds[2].fd = pThis->fdClient;
        for (unsigned i = 0; i < RT_ELEMENTS(aFds); i++)
        {
            aFds[i].events  = POLLIN;
            aFds[i].revents = 0;
        }

        int cReady = poll(aFds, RT_ELEMENTS(aFds), cMsTimeout);
        if (cReady < 0)
        {
            if (errno == EINTR)
                continue;
            LogRel(("VMI: poll failed: errno=%d, server stopped\n", errno));
            break;
        }

        if (aFds[0].revents)
        {
            char abWake[64];
            while (read(pThis->afdWakeup[0], abWake, sizeof(abWake)) > 0)
                { /* Drain the nonblocking pipe. */ }
            if (ASMAtomicReadBool(&pThis->fTerminating))
                break;
            if (pThis->fdClient >= 0 && !vmiR3SendEvents(pThis))
                vmiR3Disconnect(pThis);
        }
        if (   aFds[2].revents
            && pThis->fdClient >= 0 /* not disconnected by a failed event send */
            && !vmiR3HandleMsg(pThis))
            vmiR3Disconnect(pThis);
        if (aFds[1].revents)
            vmiR3Accept(pThis);
    }

    if (pThis->fdClient >= 0)
        vmiR3Disconnect(pThis);
    return VINF_SUCCESS;
}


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
static int vmiR3RemoveStaleSocket(PVMIR3 pThis, struct sockaddr_un const *pAddr)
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
static int vmiR3Listen(PVMIR3 pThis)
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


/**
 * Starts the VBoxVMI server if the VM config enables it.
 *
 * @returns VBox status code, with the VM error set on failure.
 * @param   pUVM        The user mode VM handle.
 * @param   ppvVmi      Where to store the server instance, NULL if disabled.
 */
VMMR3_INT_DECL(int) VMIR3Create(PUVM pUVM, void **ppvVmi)
{
    *ppvVmi = NULL;

    PCFGMNODE pCfg = CFGMR3GetChild(CFGMR3GetRootU(pUVM), "VMI");
    int rc = CFGMR3ValidateConfig(pCfg, "/VMI/", "Enabled|SocketPath|HiddenPages", "", "VMI", 0 /*iInstance*/);
    if (RT_FAILURE(rc))
        return rc;
    bool fEnabled;
    rc = CFGMR3QueryBoolDef(pCfg, "Enabled", &fEnabled, false);
    if (RT_FAILURE(rc))
        return VM_SET_ERROR_U(pUVM, rc, "Configuration error: Failed querying \"VMI/Enabled\"");
    if (!fEnabled)
        return VINF_SUCCESS;

    PVMIR3 pThis = (PVMIR3)RTMemAllocZ(sizeof(*pThis));
    if (!pThis)
        return VERR_NO_MEMORY;
    pThis->pUVM         = pUVM;
    pThis->hThread      = NIL_RTTHREAD;
    pThis->fdListen     = -1;
    pThis->fdClient     = -1;
    pThis->hMtxClient   = NIL_RTSEMFASTMUTEX;
    pThis->hMtxEvents   = NIL_RTSEMFASTMUTEX;
    pThis->hEvtHeld     = NIL_RTSEMEVENT;
    pThis->afdWakeup[0] = -1;
    pThis->afdWakeup[1] = -1;

    /* Main sets the default, <VBox user home>/vmi/<VM UUID>.sock. */
    rc = CFGMR3QueryStringAlloc(pCfg, "SocketPath", &pThis->pszPath);
    if (RT_FAILURE(rc))
        rc = VM_SET_ERROR_U(pUVM, rc, "Configuration error: Failed querying \"VMI/SocketPath\"");
    if (RT_SUCCESS(rc))
        rc = RTSemFastMutexCreate(&pThis->hMtxClient);
    if (RT_SUCCESS(rc))
        rc = RTSemFastMutexCreate(&pThis->hMtxEvents);
    if (RT_SUCCESS(rc))
        rc = RTSemEventCreate(&pThis->hEvtHeld);
    if (RT_SUCCESS(rc))
    {
        pThis->paEvents = (VMIEVENT *)RTMemAllocZ(pUVM->cCpus * sizeof(*pThis->paEvents));
        pThis->paCpus = (PVMIR3CPU)RTMemAllocZ(pUVM->cCpus * sizeof(*pThis->paCpus));
        pThis->pbHiddenAllocated = (uint8_t *)RTMemAllocZ(pUVM->pVM->pgm.s.cVmiHiddenPages);
        if (   !pThis->paEvents || !pThis->paCpus
            || (pUVM->pVM->pgm.s.cVmiHiddenPages && !pThis->pbHiddenAllocated))
            rc = VERR_NO_MEMORY;
    }
    if (RT_SUCCESS(rc))
        rc = vmiR3Listen(pThis);
    if (RT_SUCCESS(rc) && pipe2(pThis->afdWakeup, O_CLOEXEC | O_NONBLOCK) != 0)
        rc = VM_SET_ERROR_U(pUVM, RTErrConvertFromErrno(errno), "VMI: pipe2 failed");
    if (RT_SUCCESS(rc))
    {
        rc = VMR3AtStateRegister(pUVM, vmiR3AtState, pThis);
        pThis->fAtStateRegistered = RT_SUCCESS(rc);
    }
    if (RT_SUCCESS(rc))
    {
        /* EMTs may raise an event as soon as the server accepts a client. */
        *ppvVmi = pThis;
        rc = RTThreadCreate(&pThis->hThread, vmiR3Thread, pThis, 0 /*cbStack*/, RTTHREADTYPE_IO,
                            RTTHREADFLAGS_WAITABLE, "VMI");
        if (RT_SUCCESS(rc))
        {
            LogRel(("VMI: Listening on %s\n", pThis->pszPath));
            return VINF_SUCCESS;
        }
        pThis->hThread = NIL_RTTHREAD;
        *ppvVmi = NULL;
        rc = VM_SET_ERROR_U(pUVM, rc, "VMI: Failed to create the server thread");
    }

    VMIR3Terminate(pUVM, pThis);
    return rc;
}


/**
 * Stops the VBoxVMI server, disconnecting the client and removing the socket.
 *
 * Called by VMR3Destroy before the EMTs stop serving requests, so the server
 * thread can still finish a request it routed to an EMT.  Never waits for the
 * thread indefinitely.
 *
 * @param   pUVM        The user mode VM handle.
 * @param   pvVmi       The server instance from VMIR3Create, NULL is fine.
 */
VMMR3_INT_DECL(void) VMIR3Terminate(PUVM pUVM, void *pvVmi)
{
    PVMIR3 pThis = (PVMIR3)pvVmi;
    if (!pThis)
        return;


    if (pThis->hThread != NIL_RTTHREAD)
    {
        ASMAtomicWriteBool(&pThis->fTerminating, true);
        vmiR3Wakeup(pThis);

        /* Unblock a send to or recv from the client. */
        RTSemFastMutexRequest(pThis->hMtxClient);
        if (pThis->fdClient >= 0)
            shutdown(pThis->fdClient, SHUT_RDWR);
        RTSemFastMutexRelease(pThis->hMtxClient);

        int rc = RTThreadWait(pThis->hThread, VMI_TERM_TIMEOUT_MS, NULL);
        if (RT_FAILURE(rc))
        {
            /* The thread still uses the instance: leak it rather than hang the VM teardown. */
            LogRel(("VMI: The server thread did not stop (%Rrc), abandoning it\n", rc));
            return;
        }
        PVM pVM = pUVM->pVM;
        if (pVM)
        {
            LogRel(("VMI: Performance: %llu pool clears, %llu ring-3 EPT exits\n",
                    pVM->pgm.s.cVmiPoolClears, pVM->pgm.s.cVmiRing3Exits));
            /* No EMT runs guest code any more (VM off or never started). */
            if (pVM->pgm.s.paVmiPageHashR3)
            {
                pVM->pgm.s.paVmiPageHashR0 = NIL_RTR0PTR;
                SUPR3PageFreeEx(pVM->pgm.s.paVmiPageHashR3,
                                RT_ALIGN_32(PGM_VMI_HASH_TABLE_SIZE * sizeof(PGMVMIPAGEHASH), HOST_PAGE_SIZE) >> HOST_PAGE_SHIFT);
                pVM->pgm.s.paVmiPageHashR3 = NULL;
            }
        }
    }
    if (pThis->fAtStateRegistered)
    {
        int rc = VMR3AtStateDeregister(pUVM, vmiR3AtState, pThis);
        AssertRC(rc);
        pThis->fAtStateRegistered = false;
    }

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
    RTSemFastMutexDestroy(pThis->hMtxClient);
    if (pThis->hMtxEvents != NIL_RTSEMFASTMUTEX)
        RTSemFastMutexDestroy(pThis->hMtxEvents);
    RTSemEventDestroy(pThis->hEvtHeld);
    RTMemFree(pThis->paEvents);
    RTMemFree(pThis->paCpus);
    RTMemFree(pThis->pbHiddenAllocated);
    MMR3HeapFree(pThis->pszPath);
    RTMemFree(pThis);
}
