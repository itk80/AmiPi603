// SPDX-License-Identifier: MPL-2.0
#include "gui_runner.h"
#include <interfaces/intuition.h>
#include <interfaces/asl.h>
#include <interfaces/listbrowser.h>
#include <classes/window.h>
#include <gadgets/layout.h>
#include <gadgets/chooser.h>
#include <gadgets/integer.h>
#include <gadgets/string.h>
#include <gadgets/listbrowser.h>
#include <gadgets/fuelgauge.h>
#include <images/bevel.h>
#include <workbench/startup.h>

static const char version[] __attribute__((used)) = "$VER: PiBench 1.0 (26.12.2026)";

#define TAG(k,v) {k, (uintptr_t)(v)}
#define TAGS(...) ((struct TagItem[]){__VA_ARGS__, {TAG_DONE, 0}})
#define NEW(c,...) intuition->NewObjectA(intuition, classes[c], NULL, TAGS(__VA_ARGS__))
enum class_index { WINDOW, LAYOUT, CHOOSER, INTEGER, STRING, BUTTON, BROWSER, GAUGE, CLASS_COUNT };
enum control { TEST = 1, SIZE, ITERATIONS, SEED, TRIALS, RUN_CUSTOM, RUN_QUICK, RUN_FULL,
               STOP, SAVE_JSON, RESULTS, PROGRESS, STATUS, CONTROL_COUNT };
static const char *const class_names[] = {"window.class", "gadgets/layout.gadget",
    "gadgets/chooser.gadget", "gadgets/integer.gadget", "gadgets/string.gadget",
    "gadgets/button.gadget", "gadgets/listbrowser.gadget", "gadgets/fuelgauge.gadget"};
static const char *const descriptions[] = {
    "G01   Read one page", "G02   Write one page", "G03   Stream reads", "G04   Stream writes",
    "G05   Read shuffled pages", "G06   Write shuffled pages", "G07   Follow a page chain",
    "G08   Compare consecutive passes", "G09   Allocate and free memory", "G10   Task round trip",
    "G11   Copy words", "G12   Call code across pages", "G13   Integer work",
    "G14   Floating point work", "G15   Call 68k code", NULL
};
static struct ColumnInfo columns[] = {{19,"Test / size",CIF_DRAGGABLE}, {10,"Trial",CIF_DRAGGABLE},
    {22,"Result",CIF_DRAGGABLE}, {49,"Details",CIF_DRAGGABLE}, {-1,(CONST_STRPTR)-1,0}};
static struct IntuitionIFace *intuition;
static struct AslIFace *asl;
static struct ListBrowserIFace *browser;
static struct ClassLibrary *class_libs[CLASS_COUNT];
static Class *classes[CLASS_COUNT];
static Object *gad[CONTROL_COUNT], *window_object, *root_layout;
static struct Window *window;
static struct List labels;
static port *events;
static int closing, unmeasured;
static char cliff_note[192];
static struct g07_reference reference;

/* The GUI owns history and the BOOPSI tree. A worker owns the engine until DOS returns its death message. */
struct session {
    death_notice death;
    message update;
    port *parent;
    enum preset mode;
    enum outcome outcome;
    enum event_kind kind;
    struct settings selection;
    struct event event;
    uint32_t stop;
    int accepted;
};
static struct session *active;
struct saved { struct saved *next; struct event event; };
static struct saved *history, **tail = &history, **case_start;

struct textbuf { char str[192]; unsigned n; };
static void put_text(struct textbuf *b, const char *s)
{
    while (*s && b->n + 1 < sizeof(b->str)) b->str[b->n++] = *s++;
    b->str[b->n] = 0;
}
static void put_uint(struct textbuf *b, uint64_t n)
{
    char d[21], *p = d + sizeof(d) - 1;
    *p = 0;
    do { *--p = '0' + n % 10; } while ((n /= 10));
    put_text(b,p);
}
static void put_value(struct textbuf *b, double value)
{
    if (!(value >= 0 && value < 1e15)) { put_text(b, "out of range"); return; }
    uint64_t scaled = du64(value * 1000 + 0.5);
    put_uint(b, scaled/1000);
    char frac[] = {'.', '0'+(scaled/100)%10, '0'+(scaled/10)%10, '0'+scaled%10, 0};
    put_text(b, frac);
}
static void set(unsigned id, uint32_t attr, uintptr_t v)
{
    intuition->RefreshSetGadgetAttrsA(intuition, (struct Gadget *)gad[id], window, NULL,
                                      TAGS(TAG(attr,v)));
}
static uint32_t get(Object *o, uint32_t attr)
{
    uint32 v = 0;
    intuition->GetAttr(intuition, attr, o, &v);
    return v;
}
static void status(const char *s) { set(STATUS, STRINGA_TextVal, (uintptr_t)s); }

static void buttons(void)
{
    for (unsigned id = TEST; id <= RUN_FULL; ++id) set(id, GA_Disabled, active != NULL);
    set(STOP, GA_Disabled, !active || __atomic_load_n(&active->stop, __ATOMIC_RELAXED));
    set(SAVE_JSON, GA_Disabled, active || !history);
    if (!active) {
        unsigned id = get(gad[TEST],CHOOSER_Selected)+1;
        set(SIZE,GA_Disabled,id == 1 || id == 2 || id == 10 || id >= 13);
        set(ITERATIONS,GA_Disabled,id == 8);
    }
}

static struct textbuf case_name(const struct settings *s)
{
    struct textbuf b = {{0},0};
    put_text(&b, s->id < 10 ? "G0" : "G");
    put_uint(&b, s->id);
    put_text(&b," / ");
    if (s->bytes % MIB == 0) { put_uint(&b,s->bytes/MIB); put_text(&b," MiB"); }
    else { put_uint(&b,s->bytes/1024); put_text(&b," KiB"); }
    return b;
}

static int list_row(const char *shape, const char *trial, const char *value, const char *detail)
{
    struct TagItem tags[] = {
        TAG(LBNA_Column,0), TAG(LBNCA_CopyText,TRUE), TAG(LBNCA_Text,shape),
        TAG(LBNA_Column,1), TAG(LBNCA_CopyText,TRUE), TAG(LBNCA_Text,trial),
        TAG(LBNA_Column,2), TAG(LBNCA_CopyText,TRUE), TAG(LBNCA_Text,value),
        TAG(LBNA_Column,3), TAG(LBNCA_CopyText,TRUE), TAG(LBNCA_Text,detail), {TAG_DONE,0}
    };
    struct lbAddNode m = {LBM_ADDNODE,NULL,(struct Node *)-1,tags};
    if (!intuition->DoGadgetMethodA(intuition,(struct Gadget *)gad[RESULTS],window,NULL,(Msg)&m))
        return 0;
    set(RESULTS,LISTBROWSER_Position,LBP_BOTTOM);
    return 1;
}

static void discard_from(struct saved **from)
{
    while (*from) {
        struct saved *s = *from;
        *from = s->next;
        release(s);
    }
    tail = from;
}

static int update(enum event_kind kind, const struct event *e)
{
    struct textbuf shape = case_name(&e->settings), detail = {{0},0};
    if (kind == BEGIN_CASE || kind == CALIBRATING) {
        if (kind == BEGIN_CASE) case_start = tail;
        put_text(&detail,kind == BEGIN_CASE ? "Measuring " : "Calibrating ");
        put_text(&detail,shape.str);
        put_text(&detail,"  |  iterations "); put_uint(&detail,e->settings.iterations);
        status(detail.str);
    } else if (kind == RETRY_CASE) {
        discard_from(case_start);
        set(PROGRESS,FUELGAUGE_Level,e->done);
        return list_row(shape.str,"Retry","Under 0.5 s","Previous attempt excluded from export");
    } else {
        if (kind == TRIAL_RESULT) {
            struct saved *s = exec->AllocVecTagList(exec,sizeof(*s),NULL);
            if (!s) return 0;
            s->next = NULL;
            s->event = *e;
            *tail = s;
            tail = &s->next;
            set(PROGRESS,FUELGAUGE_Level,e->done);
        }
        for (unsigned i = 0; i < e->pair.count; ++i) {
            struct textbuf trial = {{0},0}, value = {{0},0};
            detail = (struct textbuf){{0},0};
            if (kind == CASE_SUMMARY) {
                if (!e->valid) unmeasured = 1;
                put_text(&trial,"Median");
                if (!e->valid) put_text(&detail,"Case has unavailable or failed trials");
                else {
                    put_value(&value,e->stats[i].median);
                    put_text(&detail,"IQR "); put_value(&detail,e->stats[i].iqr);
                    put_text(&detail,"   Min "); put_value(&detail,e->stats[i].minimum);
                    put_text(&detail,"   Max "); put_value(&detail,e->stats[i].maximum);
                }
            } else {
                const struct sample *s = &e->pair.samples[i];
                put_uint(&trial,e->trial); put_text(&trial,"/"); put_uint(&trial,e->settings.trials);
                put_text(&detail,s->status);
                if (same(s->status,"PASS")) {
                    put_value(&value,metric(&e->settings,s));
                    put_text(&detail,"   "); put_value(&detail,elapsed_ns(s)/1e6); put_text(&detail," ms");
                }
            }
            if (value.n) { put_text(&value," "); put_text(&value,unit(e->settings.id)); }
            if (e->pair.count == 2) { put_text(&trial," "); put_text(&trial,i ? "2nd" : "1st"); }
            if (!list_row(shape.str,trial.str,value.str,detail.str)) return 0;
        }
    }
    if (kind == CASE_SUMMARY && e->valid && e->settings.id == 7) {
        double ratio = compare_g07(&reference,&e->settings,e->stats[0].median);
        if (e->settings.bytes > 16*MIB) {
            detail = (struct textbuf){{0},0};
            if (ratio > 0) {
                put_text(&detail,"G07: "); put_value(&detail,ratio);
                put_text(&detail,"x the time per access at "); put_uint(&detail,reference.bytes/1024);
                put_text(&detail," KiB. ");
            }
            put_text(&detail,"A translation cache smaller than the working set shows as a higher time here.");
            memcpy(cliff_note,detail.str,detail.n+1);
            status(cliff_note);
            return list_row(shape.str,"Capacity","16 MiB",cliff_note);
        }
    }
    return 1;
}

static int post_event(void *arg, enum event_kind kind, const struct event *e)
{
    struct session *s = arg;
    s->kind = kind;
    s->event = *e;
    send_token(s->parent,&s->update);
    receive(s->update.mn_ReplyPort);
    return s->accepted;
}

static int bench_worker(char *args, int len, struct ExecBase *sys)
{
    (void)args; (void)len;
    struct ExecIFace *iface = (struct ExecIFace *)sys->MainInterface;
    struct session *s = iface->FindTask(iface,NULL)->tc_UserData;
    port *reply = new_port();
    if (!reply) { s->outcome = NO_MEMORY; return 20; }
    s->update.mn_ReplyPort = reply;
    s->outcome = execute_plan(s->mode,s->selection,&s->stop,post_event,s);
    free_port(reply);
    return s->outcome == FINISHED || s->outcome == STOPPED ? 0 : 10;
}

static void start(enum preset mode)
{
    if (active) return;
    struct settings w = {get(gad[TEST],CHOOSER_Selected)+1, get(gad[SIZE],INTEGER_Number)*1024,
                         get(gad[ITERATIONS],INTEGER_Number), 41, get(gad[TRIALS],INTEGER_Number)};
    const char *seed_text = (const char *)get(gad[SEED],STRINGA_TextVal);
    if (mode == SELECTION && (!seed_text || !decimal(seed_text,&w.seed)
                              || !valid_settings(&w))) {
        status("Check seed (0..4294967295), page size (4 KiB steps) and test limits.");
        return;
    }
    struct session *s = exec->AllocVecTagList(exec,sizeof(*s),TAGS(TAG(AVT_Type,MEMF_SHARED)));
    if (!s) { status("Insufficient shared memory."); return; }
    *s = (struct session){0};
    s->selection = w;
    s->mode = mode;
    s->parent = events;
    s->outcome = BAD_SAMPLE;
    s->death.dm_Msg.mn_ReplyPort = events;
    s->death.dm_Msg.mn_Length = sizeof(s->death);
    s->update.mn_Length = sizeof(s->update);
    struct TagItem tags[] = {TAG(NP_Start,bench_worker), TAG(NP_Name,"AMB GUI worker"),
        TAG(NP_Child,TRUE), TAG(NP_UserData,s), TAG(NP_StackSize,65536),
        TAG(NP_NotifyOnDeathMessage,&s->death), {TAG_DONE,0}};
    if (!dos->CreateNewProc(dos,tags)) { release(s); status("Could not start worker."); return; }
    active = s;
    unmeasured = 0;
    cliff_note[0] = 0;
    set(PROGRESS,FUELGAUGE_Max,mode == FULL ? 140 : mode == QUICK ? 9 : w.trials);
    set(PROGRESS,FUELGAUGE_Level,0);
    buttons();
    status("Starting worker...");
}

static void stop(void)
{
    if (!active) return;
    __atomic_store_n(&active->stop,1,__ATOMIC_RELEASE);
    set(STOP,GA_Disabled,TRUE);
    status("Stopping at a safe point...");
}

static void drain_events(void)
{
    message *m = exec->GetMsg(exec,events);
    if (m) {
        if (active && m == &active->update) {
            active->accepted = closing || update(active->kind,&active->event);
            exec->ReplyMsg(exec,m);
        } else if (active && m == &active->death.dm_Msg) {
            enum outcome rc = active->outcome;
            if (active->death.dm_ReturnCode && rc == FINISHED) rc = BAD_SAMPLE;
            release(active);
            active = NULL;
            static const char *const messages[] = {"Complete. Results ready to save.",
                "Stopped. Completed trials are available to save.", "Benchmark failed. Check the trial results.",
                "Insufficient memory for the run or its results.", "Exec reported no timebase frequency.",
                "Could not reach the full-sweep duration within the iteration or probe limit."};
            const char *last_status = messages[rc];
            if (rc == FINISHED && cliff_note[0]) last_status = cliff_note;
            if (rc == FINISHED && unmeasured) last_status = "Finished with unavailable trials. See Results.";
            status(last_status);
            buttons();
        }
    }
}

/* Stage a complete stream on the destination volume before replacing any old file. */
static const char *write_export(const char *drawer, const char *file)
{
    /* ASL/save runs only on the GUI task. Keep path buffers off the Shell stack. */
    static char dest[1024], dir[1024], staged[1024], backup[1024];
    dest[0] = dir[0] = staged[0] = backup[0] = 0;
    struct textbuf tmp = {{0},0};
    put_text(&tmp,"AMB-save-"); put_uint(&tmp,ticks());
    if (!dos->AddPart(dos,dest,drawer,sizeof(dest)) || !dos->AddPart(dos,dest,file,sizeof(dest))
        || !dos->AddPart(dos,dir,drawer,sizeof(dir)) || !dos->AddPart(dos,dir,tmp.str,sizeof(dir))
        || !dos->AddPart(dos,staged,dir,sizeof(staged)) || !dos->AddPart(dos,staged,"new",sizeof(staged))
        || !dos->AddPart(dos,backup,dir,sizeof(backup)) || !dos->AddPart(dos,backup,"original",sizeof(backup)))
        return "Save failed: path too long.";
    BPTR old = dos->Lock(dos,dest,SHARED_LOCK);
    if (old) {
        struct ExamineData *info = dos->ExamineObject(dos,TAGS(TAG(EX_FileLockInput,old)));
        int regular = info && EXD_IS_FILE(info);
        if (info) dos->FreeDosObject(dos,DOS_EXAMINEDATA,info);
        dos->UnLock(dos,old);
        if (!regular) return "Choose a regular file.";
        struct EasyStruct confirm = {sizeof(confirm),0,"Save JSONL","Replace the selected file?",
                                     "Replace|Cancel",NULL,NULL};
        if (!intuition->EasyRequestArgs(intuition,window,&confirm,NULL,NULL)) return "Save cancelled.";
    } else if (dos->IoErr(dos) != ERROR_OBJECT_NOT_FOUND) return "Cannot access the destination.";
    BPTR folder = dos->CreateDir(dos,dir);
    if (!folder) return "Cannot create a temporary drawer at the destination.";
    dos->UnLock(dos,folder);
    output = dos->Open(dos,staged,MODE_NEWFILE);
    int ok = !!output;
    if (output) {
        for (struct saved *s = history; s && ok; s = s->next) ok = save_pair(&s->event);
        if (!dos->Close(dos,output)) ok = 0;
        output = 0;
    }
    int moved = 0;
    if (ok && old) ok = moved = !!dos->Rename(dos,dest,backup);
    if (ok) ok = !!dos->Rename(dos,staged,dest);
    if (!ok) {
        if (moved && !dos->Rename(dos,backup,dest)) {
            struct EasyStruct warn = {sizeof(warn),0,"Save recovery",
                "The original file is at:\n%s", "OK",NULL,NULL};
            const char *args[] = {backup};
            intuition->EasyRequestArgs(intuition,window,&warn,NULL,args);
            return "Save failed. Recovery drawer preserved.";
        }
        dos->Delete(dos,staged);
    } else if (moved) dos->Delete(dos,backup);
    dos->Delete(dos,dir);
    return ok ? "Saved completed trials as JSON Lines." : "Save failed. Results remain available.";
}

static void save_results(void)
{
    if (active || !history) return;
    struct FileRequester *fr = asl->AllocAslRequest(asl,ASL_FileRequest,TAGS(
        TAG(ASLFR_Window,window), TAG(ASLFR_SleepWindow,TRUE), TAG(ASLFR_DoSaveMode,TRUE),
        TAG(ASLFR_TitleText,"Save benchmark results"), TAG(ASLFR_InitialDrawer,"RAM:"),
        TAG(ASLFR_InitialFile,"mmu-results.jsonl")));
    if (!fr) { status("Could not allocate the ASL requester."); return; }
    if (asl->AslRequest(asl,fr,NULL) && fr->fr_File && *fr->fr_File)
        status(write_export(fr->fr_Drawer,fr->fr_File));
    asl->FreeAslRequest(asl,fr);
}

static Object *layout(unsigned orientation, const char *title)
{
    return NEW(LAYOUT,TAG(LAYOUT_Orientation,orientation), TAG(LAYOUT_SpaceOuter,TRUE),
               TAG(LAYOUT_SpaceInner,TRUE), TAG(LAYOUT_BevelStyle,title ? BVS_GROUP : BVS_NONE),
               TAG(LAYOUT_Label,title));
}

/* On success the layout owns the child. Failed additions are disposed here. */
static Object *attach(Object *parent, Object *child, unsigned weight)
{
    if (!child) return NULL;
    struct lmAddChild msg = {LM_ADDCHILD,NULL,child,TAGS(TAG(CHILD_WeightedHeight,weight))};
    if (intuition->IDoMethodA(intuition,parent,(Msg)&msg)) return child;
    intuition->DisposeObject(intuition,child);
    return NULL;
}
static Object *integer(unsigned id, unsigned value, unsigned max, unsigned digits)
{
    return NEW(INTEGER,TAG(GA_ID,id), TAG(GA_RelVerify,TRUE), TAG(GA_TabCycle,TRUE),
               TAG(INTEGER_Minimum,1), TAG(INTEGER_Maximum,max), TAG(INTEGER_Number,value),
               TAG(INTEGER_MaxChars,digits), TAG(INTEGER_MinVisible,digits));
}
static int make_window(void)
{
    root_layout = layout(LAYOUT_ORIENT_VERT,NULL);
    if (!root_layout) return 0;
    Object *config = attach(root_layout,layout(LAYOUT_ORIENT_VERT,"Workload"),0);
    if (!config) return 0;
    gad[TEST] = attach(config,NEW(CHOOSER,TAG(GA_ID,TEST),TAG(GA_RelVerify,TRUE),
        TAG(CHOOSER_PopUp,TRUE),TAG(CHOOSER_LabelArray,descriptions),TAG(CHOOSER_MaxLabels,12)),0);
    Object *fields = attach(config,layout(LAYOUT_ORIENT_HORIZ,NULL),0);
    if (!fields || !gad[TEST]) return 0;
    static const char *const titles[] = {"Size (KiB)", "Iterations", "Seed", "Trials"};
    for (unsigned id = SIZE; id <= TRIALS; ++id) {
        Object *field = attach(fields,layout(LAYOUT_ORIENT_VERT,titles[id-SIZE]),0);
        if (!field) return 0;
        Object *input;
        if (id == SEED)
            input = NEW(STRING,TAG(GA_ID,id),TAG(GA_TabCycle,TRUE),TAG(STRINGA_MaxChars,11),
                        TAG(STRINGA_MinVisible,10),TAG(STRINGA_TextVal,"41"));
        else if (id == SIZE) input = integer(id,4,131072,6);
        else if (id == ITERATIONS) input = integer(id,1000,100000000,9);
        else input = integer(id,3,10000,5);
        if (!(gad[id] = attach(field,input,0))) return 0;
    }
    Object *actions = attach(root_layout,layout(LAYOUT_ORIENT_HORIZ,NULL),0);
    if (!actions) return 0;
    static const char *const captions[] = {"Run selection","Quick","Full sweep","Stop","Save JSONL..."};
    for (unsigned id = RUN_CUSTOM; id <= SAVE_JSON; ++id) {
        gad[id] = attach(actions,NEW(BUTTON,TAG(GA_ID,id),TAG(GA_RelVerify,TRUE),
            TAG(GA_Text,captions[id-RUN_CUSTOM]),TAG(GA_Disabled,id == STOP || id == SAVE_JSON)),0);
        if (!gad[id]) return 0;
    }
    gad[RESULTS] = attach(root_layout,NEW(BROWSER,TAG(GA_ID,RESULTS),TAG(LISTBROWSER_Labels,&labels),
        TAG(LISTBROWSER_ColumnInfo,columns),TAG(LISTBROWSER_ColumnTitles,TRUE),
        TAG(LISTBROWSER_MinVisible,8),TAG(LISTBROWSER_Striping,LBS_ROWS),
        TAG(LISTBROWSER_HorizontalProp,TRUE)),100);
    gad[PROGRESS] = attach(root_layout,NEW(GAUGE,TAG(FUELGAUGE_Max,1),TAG(FUELGAUGE_Level,0),
        TAG(FUELGAUGE_Orientation,FGORIENT_HORIZ),TAG(FUELGAUGE_Percent,TRUE)),0);
    gad[STATUS] = attach(root_layout,NEW(STRING,TAG(GA_ReadOnly,TRUE),TAG(STRINGA_MaxChars,192),
        TAG(STRINGA_TextVal,"Ready. Choose a workload or run a preset.")),0);
    if (!gad[RESULTS] || !gad[PROGRESS] || !gad[STATUS]) return 0;
    window_object = NEW(WINDOW,TAG(WA_Title,"AmiPi MMU Benchmark"),TAG(WA_CloseGadget,TRUE),
        TAG(WA_DragBar,TRUE),TAG(WA_DepthGadget,TRUE),TAG(WA_SizeGadget,TRUE),TAG(WA_Activate,TRUE),
        TAG(WA_AutoAdjust,TRUE),TAG(WA_IDCMP,IDCMP_GADGETUP | IDCMP_CLOSEWINDOW | IDCMP_EXTENDEDMOUSE),
        TAG(WA_InnerWidth,800),TAG(WINDOW_Position,WPOS_CENTERSCREEN),TAG(WINDOW_Layout,root_layout));
    if (!window_object) return 0;
    root_layout = NULL; /* window.class disposes its root layout. */
    uint32_t open = WM_OPEN;
    window = (struct Window *)intuition->IDoMethodA(intuition,window_object,(Msg)&open);
    return window != NULL;
}

static void choose_test(void)
{
    unsigned id = get(gad[TEST],CHOOSER_Selected)+1;
    for (unsigned i = 0; i < sizeof full_plan / sizeof *full_plan; ++i) {
        if (full_plan[i].id == id) {
            set(SIZE,INTEGER_Number,full_plan[i].bytes/1024);
            set(ITERATIONS,INTEGER_Number,full_plan[i].iterations);
            set(SIZE,GA_Disabled,id == 1 || id == 2 || id == 10 || id >= 13);
            set(ITERATIONS,GA_Disabled,id == 8);
            return;
        }
    }
}

static void event_loop(void)
{
    uint32_t signals = get(window_object,WINDOW_SigMask) | (1u << events->mp_SigBit) | SIGBREAKF_CTRL_C;
    while (!closing || active) {
        uint32_t sig = exec->Wait(exec,signals);
        if (sig & SIGBREAKF_CTRL_C) { closing = 1; stop(); }
        int16 code = 0;
        struct wmHandle m = {WM_HANDLEINPUT,&code};
        uint32_t ev;
        while ((ev = intuition->IDoMethodA(intuition,window_object,(Msg)&m)) != WMHI_LASTMSG) {
            if ((ev & WMHI_CLASSMASK) == WMHI_CLOSEWINDOW) { closing = 1; stop(); }
            if (closing || (ev & WMHI_CLASSMASK) != WMHI_GADGETUP) continue;
            switch (ev & WMHI_GADGETMASK) {
            case TEST: if (!active) choose_test(); break;
            case RUN_CUSTOM: start(SELECTION); break;
            case RUN_QUICK: start(QUICK); break;
            case RUN_FULL: start(FULL); break;
            case STOP: stop(); break;
            case SAVE_JSON: save_results(); break;
            }
        }
        drain_events();
    }
}

int _start(char *args, int length, struct ExecBase *sys)
{
    (void)args; (void)length;
    exec = (struct ExecIFace *)sys->MainInterface;
    struct Process *me = (struct Process *)exec->FindTask(exec,NULL);
    struct Message *wb = me->pr_CLI ? NULL : receive(&me->pr_MsgPort);
    struct Library *doslib = exec->OpenLibrary(exec,"dos.library",52);
    struct Library *intlib = exec->OpenLibrary(exec,"intuition.library",52);
    struct Library *asllib = exec->OpenLibrary(exec,"asl.library",52);
    int rc = 20;
    if (doslib) dos = (struct DOSIFace *)exec->GetInterface(exec,doslib,"main",1,NULL);
    if (intlib) intuition = (struct IntuitionIFace *)exec->GetInterface(exec,intlib,"main",1,NULL);
    if (asllib) asl = (struct AslIFace *)exec->GetInterface(exec,asllib,"main",1,NULL);
    exec->NewList(exec,&labels);
    if (!dos || !intuition || !asl) goto cleanup;
    for (unsigned i = 0; i < CLASS_COUNT; ++i) {
        class_libs[i] = intuition->OpenClass(intuition,class_names[i],i == LAYOUT ? 53 : 0,&classes[i]);
        if (!class_libs[i]) goto cleanup;
        /* Earlier LM_ADDCHILD implementations reported failure after taking ownership. */
        if (i == LAYOUT && class_libs[i]->cl_Lib.lib_Version == 53
            && class_libs[i]->cl_Lib.lib_Revision < 7) goto cleanup;
    }
    browser = (struct ListBrowserIFace *)exec->GetInterface(exec,(struct Library *)class_libs[BROWSER],
                                                            "main",1,NULL);
    events = new_port();
    exec->GetCPUInfo(exec,TAGS(TAG(GCIT_TimeBaseSpeed,&hz)));
    if (!browser || !events || !make_window()) goto cleanup;
    set(SIZE,GA_Disabled,TRUE);
    event_loop();
    rc = 0;
cleanup:
    if (rc && intuition) {
        struct EasyStruct msg = {sizeof(msg),0,"AmiPi MMU Benchmark",
            "Could not open the ReAction window. Check the system classes and available memory.", "OK",NULL,NULL};
        intuition->EasyRequestArgs(intuition,NULL,&msg,NULL,NULL);
    }
    discard_from(&history);
    if (window_object) intuition->DisposeObject(intuition,window_object);
    else if (root_layout) intuition->DisposeObject(intuition,root_layout);
    if (events) free_port(events);
    if (browser) {
        browser->FreeListBrowserList(browser,&labels);
        exec->DropInterface(exec,(struct Interface *)browser);
    }
    for (int i = CLASS_COUNT-1; i >= 0; --i) if (class_libs[i]) intuition->CloseClass(intuition,class_libs[i]);
    if (asl) exec->DropInterface(exec,(struct Interface *)asl);
    if (intuition) exec->DropInterface(exec,(struct Interface *)intuition);
    if (dos) exec->DropInterface(exec,(struct Interface *)dos);
    if (asllib) exec->CloseLibrary(exec,asllib);
    if (intlib) exec->CloseLibrary(exec,intlib);
    if (doslib) exec->CloseLibrary(exec,doslib);
    if (wb) exec->ReplyMsg(exec,wb);
    return rc;
}
