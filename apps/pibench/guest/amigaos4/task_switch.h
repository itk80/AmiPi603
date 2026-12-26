// SPDX-License-Identifier: MPL-2.0
#ifdef AMB_OS4
#include <dos/dostags.h>
#include <dos/dosextens.h>

typedef struct MsgPort port;
typedef struct Message message;
typedef struct DeathMessage death_notice;
static port *new_port(void) { return exec->AllocSysObject(exec, ASOT_PORT, NULL); }
static void free_port(port *p) { exec->FreeSysObject(exec, ASOT_PORT, p); }
static void send_token(port *p, message *m) { exec->PutMsg(exec, p, m); }
static message *receive(port *p)
{
    message *m;
    while (!(m = exec->GetMsg(exec, p))) exec->WaitPort(exec, p);
    return m;
}
static int break_requested(void) { return !!(exec->SetSignal(exec, 0, 0) & SIGBREAKF_CTRL_C); }
#else
#include "../../correctness/task_native.h"
#endif

struct exchange {
    port *parent, *worker;
    message token;
    death_notice death;
    uint32_t sequence;
    int stop;
};

/* Ownership of the token and sequence word alternates at each PutMsg/GetMsg. */
static int respond(struct exchange *x)
{
#ifndef AMB_OS4
    if (getenv("AMB_NO_WORKER_PORT")) return 5;
#endif
    port *in = new_port();
    if (!in) return 5;
    x->worker = in;
    send_token(x->parent, &x->token);
    for (;;) {
        receive(in);
        if (x->stop) break;
        ++x->sequence;
        send_token(x->parent, &x->token);
    }
    free_port(in);
    return 0;
}

#ifdef AMB_OS4
static int worker_entry(char *args, int len, struct ExecBase *sys)
{
    (void)args;
    (void)len;
    struct ExecIFace *iface = (struct ExecIFace *)sys->MainInterface;
    return respond(iface->FindTask(iface, NULL)->tc_UserData);
}
#else
static void *worker_entry(void *arg)
{
    struct exchange *x = arg;
    x->death.rc = respond(x);
    send_token(x->parent, &x->death.msg);
    return NULL;
}
#endif

static struct sample task_switch(uint32_t n)
{
    struct sample r = {0, 0, 0, "SKIP"};
#ifdef AMB_OS4
    struct Library *lib = dos->Data.LibBase;
    if (lib->lib_Version < 51 || (lib->lib_Version == 51 && lib->lib_Revision < 71)) {
        r.status = "UNSUPPORTED";
        return r;
    }
    const struct TagItem mem[] = {{AVT_Type, MEMF_SHARED}, {AVT_Alignment, PAGE}, {TAG_DONE, 0}};
    struct exchange *x = exec->AllocVecTagList(exec, PAGE, mem);
#else
    struct exchange *x = allocate(PAGE);
    pthread_t thread;
#endif
    if (!x) return r;
    *x = (struct exchange){0};
    x->parent = new_port();
    if (!x->parent) { release(x); return r; }
#ifdef AMB_OS4
    x->death.dm_Msg.mn_ReplyPort = x->parent;
    x->death.dm_Msg.mn_Length = sizeof(x->death);
    x->token.mn_Length = sizeof(x->token);
    const struct TagItem tags[] = {
        {NP_Start, (uintptr_t)worker_entry}, {NP_Name, (uintptr_t)"AMB G10"},
        {NP_Child, 1}, {NP_UserData, (uintptr_t)x},
        {NP_NotifyOnDeathMessage, (uintptr_t)&x->death}, {TAG_DONE, 0}
    };
    int started = dos->CreateNewProc(dos, tags) != NULL;
#else
    int started = pthread_create(&thread, NULL, worker_entry, x) == 0;
#endif
    if (started) {
        message *received = receive(x->parent);
        if (received == &x->token) {
            uint32_t completed = 0;
            uint64_t start = ticks();
            while (completed < n) {
#ifdef AMB_GUI
            if ((completed & 255) == 0 && gui_stopping()) break;
#endif
            if ((completed & 255) == 0 && break_requested()) break;
                send_token(x->worker, &x->token);
                received = receive(x->parent);
                if (received != &x->token || x->sequence != completed+1) break;
                ++completed;
            }
            uint64_t end = ticks();
            r.ticks = end - start;
            r.checksum = x->sequence;
            r.status = end > start && completed == n ? "PASS" : "FAIL";
            if (received == &x->token) {
                x->stop = 1;
                send_token(x->worker, &x->token);
                received = receive(x->parent);
            }
        }
        /* The private parent port receives only readiness, replies, and DOS death. */
#ifdef AMB_OS4
        int child_rc = x->death.dm_ReturnCode;
        message *notice = &x->death.dm_Msg;
#else
        pthread_join(thread, NULL);
        int child_rc = x->death.rc;
        message *notice = &x->death.msg;
#endif
        if (received != notice || child_rc != (r.status[0] == 'S' ? 5 : 0)) r.status = "FAIL";
    }
    free_port(x->parent);
    release(x);
    return r;
}
