/* $Id$ */
/** @file
 * VMI - Internal header file, the transport of the VBoxVMI server.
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

#ifndef VMM_INCLUDED_SRC_include_VMIInternal_h
#define VMM_INCLUDED_SRC_include_VMIInternal_h
#ifndef RT_WITHOUT_PRAGMA_ONCE
# pragma once
#endif

#include <VBox/types.h>
#include <VBox/vmm/vmi.h>


/** @defgroup grp_vmi_int   Internals
 * @ingroup grp_vmi
 * @internal
 *
 * The transport carries whole messages between the server thread and its
 * clients, and is implemented once per host OS (VMIR3Transport-xxx.cpp).
 * Unless noted otherwise only the server thread calls it.
 * @{
 */

/** A client that doesn't read its replies for this long is dropped. */
#define VMI_SEND_TIMEOUT_MS         5000

/** Pointer to a transport instance: the endpoint clients connect to and the
 *  means to wake the server thread. */
typedef struct VMIR3TRANSPORT *PVMIR3TRANSPORT;

/** A connection to a client: a socket (Linux) or a pointer to a pipe instance (Windows). */
typedef intptr_t VMIR3CONN;
/** Pointer to a connection. */
typedef VMIR3CONN *PVMIR3CONN;
/** No connection. */
#define NIL_VMIR3CONN               ((VMIR3CONN)-1)

/** @name VMIR3TRANSPORT_EVT_XXX - What vmiR3TransportWait reports.
 * @{ */
/** vmiR3TransportWakeup was called. */
#define VMIR3TRANSPORT_EVT_WAKEUP   RT_BIT_32(0)
/** The client sent a message or disconnected: call vmiR3TransportRecv. */
#define VMIR3TRANSPORT_EVT_CLIENT   RT_BIT_32(1)
/** A client wants to connect: call vmiR3TransportAccept. */
#define VMIR3TRANSPORT_EVT_ACCEPT   RT_BIT_32(2)
/** @} */

/**
 * Creates the endpoint, accessible to the user running the VM only, and
 * listens on it.  Fails if another process uses it.
 *
 * @returns VBox status code, with the VM error set on failure.
 * @param   pUVM            The user mode VM handle.
 * @param   pszPath         The endpoint, VMI/SocketPath.  Must stay valid until
 *                          vmiR3TransportDestroy.
 * @param   ppTransport     Where to return the instance.
 */
DECLHIDDEN(int)    vmiR3TransportCreate(PUVM pUVM, const char *pszPath, PVMIR3TRANSPORT *ppTransport);

/**
 * Stops listening, removes the endpoint and frees the instance.  Every
 * connection must be closed.
 *
 * @param   pThis           The transport instance.
 */
DECLHIDDEN(void)   vmiR3TransportDestroy(PVMIR3TRANSPORT pThis);

/**
 * Wakes the server thread up from vmiR3TransportWait, now or at its next call.
 *
 * @param   pThis           The transport instance.
 * @thread  Any thread.
 */
DECLHIDDEN(void)   vmiR3TransportWakeup(PVMIR3TRANSPORT pThis);

/**
 * Waits for something to do.
 *
 * @returns VBox status code, a failure (logged) stops the server.
 * @param   pThis           The transport instance.
 * @param   hClient         The connected client, NIL_VMIR3CONN if none.
 * @param   fAccept         Whether to wait for connecting clients.
 * @param   cMsTimeout      The timeout in milliseconds, negative to wait forever.
 * @param   pfEvents        Where to return everything that is ready,
 *                          VMIR3TRANSPORT_EVT_XXX.  May be zero.
 */
DECLHIDDEN(int)    vmiR3TransportWait(PVMIR3TRANSPORT pThis, VMIR3CONN hClient, bool fAccept, int cMsTimeout,
                                      uint32_t *pfEvents);

/**
 * Accepts a connecting client.
 *
 * @returns VBox status code.
 * @retval  VERR_OUT_OF_RESOURCES if the client is still waiting to be accepted
 *          and the caller should retry later.
 * @param   pThis           The transport instance.
 * @param   phConn          Where to return the connection.
 * @param   pidProcess      Where to return the client's process ID, for logging.
 * @param   prcPeer         Where to return whether the client may be served:
 *                          VINF_SUCCESS if it runs as our user, otherwise the
 *                          status for its greeting, VERR_ACCESS_DENIED (logged)
 *                          if it runs as another one.
 */
DECLHIDDEN(int)    vmiR3TransportAccept(PVMIR3TRANSPORT pThis, PVMIR3CONN phConn, uint32_t *pidProcess, int *prcPeer);

/**
 * Sends one message, waiting VMI_SEND_TIMEOUT_MS at most.
 *
 * @returns VBox status code, VERR_TIMEOUT if the peer doesn't read.
 * @param   hConn           The connection.
 * @param   pHdr            The message header, cbMsg includes the body.
 * @param   pvBody          The body.
 * @param   cbBody          The size of the body, can be zero.
 */
DECLHIDDEN(int)    vmiR3TransportSend(VMIR3CONN hConn, VMIMSGHDR const *pHdr, void const *pvBody, size_t cbBody);

/**
 * Receives one message after VMIR3TRANSPORT_EVT_CLIENT.
 *
 * @returns The size of the message, more than VMI_MSG_SIZE_MAX if it is too
 *          big (and truncated), zero if the client is gone.
 * @param   pThis           The transport instance.
 * @param   hConn           The connection.
 * @param   ppbMsg          Where to return the message, valid until the next
 *                          vmiR3TransportWait or vmiR3TransportClose call.
 */
DECLHIDDEN(size_t) vmiR3TransportRecv(PVMIR3TRANSPORT pThis, VMIR3CONN hConn, uint8_t const **ppbMsg);

/**
 * Unblocks the server thread from sending to or receiving from the client, for
 * termination.
 *
 * @param   pThis           The transport instance.
 * @param   hConn           The connection.
 * @thread  Any thread, the caller keeps the connection from being closed.
 */
DECLHIDDEN(void)   vmiR3TransportShutdown(PVMIR3TRANSPORT pThis, VMIR3CONN hConn);

/**
 * Closes a connection.  The client can still read what was sent to it.
 *
 * @param   hConn           The connection.
 */
DECLHIDDEN(void)   vmiR3TransportClose(VMIR3CONN hConn);

/** @} */

#endif /* !VMM_INCLUDED_SRC_include_VMIInternal_h */

