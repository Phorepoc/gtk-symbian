// Copyright The Phorepoc Authors
// SPDX-License-Identifier: BSD-2-Clause
//
// phegdk_ws.cpp -- the WSERV half of the gdk-symbian backend (phegdk.dll): a full-screen RWindow showing a CFbsBitmap whose pixel memory is
// the cairo surface of a PheGdkWindow. Plain C ABI to the C half (gdksymbian.h: phe_ws_init / poll / pending / wake_fd / present / sync / beep / log).
//
// Threads. An RWsSession is NOT shareable between threads (CreateSession is unsharable; ShareAuto panics KERN-EXEC 23), so the WSERV objects (session, screen, window, gc,
// the bitmap handle) live in ONE helper thread, "WSERV": it waits (User::WaitForAnyRequest) for EventReady, RedrawReady and a command request. Events go into a ring queue plus
// one byte in a pipe, whose read end the GLib main loop select()s on, so an idle loop blocks with NO timeout and a WSERV event wakes it exactly when it arrives. The main
// thread's phe_ws_present() queues a BitBlt command and wakes the helper with RThread::RequestComplete on the command request.
//
// The window registry (phewinreg.h, core): where a window manager runs (its registry server exists), the program's display is one window of the registry: its content is the front
// bitmap itself (no copy), published only while somebody subscribed to it. A frame that composites the window makes the window-server window invisible; its actions and pointer
// events come here. Without a registry server nothing of this happens; the server is never started from here.
#include <e32std.h>
#include <e32base.h>
#include <e32debug.h>
#include <w32std.h>
#include <fbs.h>
#include "phewinreg.h"
#include <stdlib.h>
#include <utf.h>
#include <pthread.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>

extern "C" {
typedef struct { int type; int x, y, w, h; int code, scancode, ptype; } PheWsEvent;
void phe_log(const char* aMsg) { RDebug::Printf("%s", aMsg); }
int phe_ws_init(unsigned char** aPixels, int* aW, int* aH, int* aStride);
int phe_ws_poll(PheWsEvent* aEv);
void phe_ws_present(int aX, int aY, int aW, int aH);
int phe_ws_pending(void);
int phe_ws_wake_fd(void);
void phe_ws_sync(void);
void phe_ws_beep(void);
void phe_ws_window(const char* aTitle, int aW, int aH);
void phe_ws_pong(void);
}

// ---- shared state (all under gMutex) ----
static pthread_mutex_t gMutex = PTHREAD_MUTEX_INITIALIZER;
static const int KQ = 256;
static PheWsEvent gEvQ[256];          // events for the main thread
static int gEvHead, gEvTail;
struct TCmd { int x, y, w, h; };
static TCmd gCmdQ[64];                // BitBlt commands for the helper
static int gCmdHead, gCmdTail;
static TBool gHelperArmed;            // the helper's command request is pending (main must RequestComplete it to wake it)
static TRequestStatus* gCmdStPtr;
static TThreadId gHelperId;
static int gPipe[2] = { -1, -1 };

// ---- helper-thread-owned WSERV objects ----
static RWsSession gWs;
static CWsScreenDevice* gScreen;
static CWindowGc* gGc;
static RWindowGroup* gGroup;
static RWindow* gWin;
static CFbsBitmap* gBmp;

// ---- the window registry (the helper's, but for the wishes of the main thread, which are under gMutex) ----
static RPheWinReg gReg;
static TBool gRegUp;
static TInt gRegId;                   // our window's id, 0 = not registered
static TInt gRegSubs, gRegComposited; // who subscribed to it (the registry's counts)
static TRequestStatus gRegWatchSt, gRegActionSt, gRegPointerSt;
static TPheWinPointerPckg gRegPointer;
static TBuf<64> gWishTitle;           // main thread: the window's title, its size (0 = no window shown), a ping to answer
static TSize gWishSize;
static TBool gWished, gWishPong;
static TBuf<64> gTitle;               // ... as the helper has taken them
static TBool gWinOn;					// gWin is visible (ShowWin)
static TSize gShownSize;

// init hand-over
static pthread_cond_t gSyncCond = PTHREAD_COND_INITIALIZER;     // signalled whenever the helper has run every queued BitBlt
static pthread_mutex_t gInitMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gInitCond = PTHREAD_COND_INITIALIZER;
static int gInitDone, gInitErr, gRedraws;
static unsigned char* gPixels;
static int gW, gH, gStride;

static void PushEv(const PheWsEvent& aEv)
	{
	pthread_mutex_lock(&gMutex);
	const int next = (gEvTail + 1) % KQ;
	if (next != gEvHead)
		{
		gEvQ[gEvTail] = aEv;
		gEvTail = next;
		}
	pthread_mutex_unlock(&gMutex);
	}

static TBool Translate(const TWsEvent& aWs, PheWsEvent& aEv)
	{
	memset(&aEv, 0, sizeof(aEv));
	switch (aWs.Type())
		{
	case EEventKey:
		aEv.type = 1; aEv.ptype = 0; aEv.code = aWs.Key()->iCode; aEv.scancode = aWs.Key()->iScanCode;
		return ETrue;
	case EEventKeyDown:
		aEv.type = 1; aEv.ptype = 1; aEv.scancode = aWs.Key()->iScanCode;
		return ETrue;
	case EEventKeyUp:
		aEv.type = 1; aEv.ptype = 2; aEv.scancode = aWs.Key()->iScanCode;
		return ETrue;
	case EEventPointer:
		aEv.type = 2; aEv.x = aWs.Pointer()->iPosition.iX; aEv.y = aWs.Pointer()->iPosition.iY; aEv.ptype = aWs.Pointer()->iType;
		return ETrue;
	default:
		return EFalse;
		}
	}

static void Blit(int aX, int aY, int aW, int aH)
	{
	const TRect r(TPoint(aX, aY), TSize(aW, aH));
	gGc->Activate(*gWin);
	gWin->BeginRedraw(r);
	gGc->BitBlt(TPoint(aX, aY), gBmp, r);
	gWin->EndRedraw();
	gGc->Deactivate();
	gWs.Flush();
	}

static void Wake()
	{
	const char c = 1;
	write(gPipe[1], &c, 1);
	}

static void Tell(int aAction, int aW = 0, int aH = 0)
	{
	PheWsEvent e;
	memset(&e, 0, sizeof(e));
	e.type = 4; e.code = aAction; e.w = aW; e.h = aH;
	PushEv(e);
	Wake();
	}

static void RegContent(const TRect& aDamage)
	{
	if (gRegId > 0 && gRegSubs > 0)
		gReg.Content(gRegId, gBmp->Handle(), aDamage);
	}

// the registry's window follows the program's wishes; connects when a registry server is there
static void RegUpdate()
	{
	if (!gRegUp)
		{
		if (gShownSize.iWidth <= 0)
			return;
		TFindServer find(KPheWinRegServer);
		TFullName name;
		if (find.Next(name) != KErrNone || gReg.Connect() != KErrNone)
			return;
		gRegUp = ETrue;
		gReg.Watchers(-1, gRegWatchSt);
		gReg.ActionNotify(gRegActionSt);
		gReg.PointerNotify(gRegPointer, gRegPointerSt);
		}
	if (gShownSize.iWidth <= 0)
		{
		if (gRegId > 0)
			gReg.Remove(gRegId);
		gRegId = 0;
		return;
		}
	TPheWinInfo info;
	info.iId = gRegId;
	info.iType = EPheWinNormal;
	info.iGeometry = TRect(gShownSize);
	info.iTitle = gTitle;
	if (gRegId > 0)
		{
		gReg.Update(info);
		return;
		}
	if (gReg.Register(info) != KErrNone)
		return;
	gRegId = info.iId;
	gReg.SetAppUid(gRegId, RProcess().Type().MostDerived());
	RDebug::Printf("[phegdkwin] registry window %d, %dx%d", gRegId, gShownSize.iWidth, gShownSize.iHeight);
	}

// our window is on the screen while the program shows a window and no window manager composites it: until then whatever is behind stays to be seen
// (a program that starts: the desktop's own picture of the start)
static void ShowWin()
	{
	const TBool on = gShownSize.iWidth > 0 && !gRegComposited;
	if (!on == !gWinOn)
		return;
	gWinOn = on;
	gWin->SetVisible(on);
	gWs.Flush();
	}

static void RegGone()
	{
	gRegUp = EFalse;
	gRegId = 0;
	gRegSubs = 0;
	gReg.Close();
	if (gRegComposited)
		{
		gRegComposited = 0;
		ShowWin();
		Tell(EPheWinActResize, gW, gH);
		}
	}

static void RegWatchers()
	{
	static TPheWinInfo list[48];
	TPtr8 p((TUint8*)list, 0, sizeof(list));
	const TInt n = Min(gReg.List(p), 48);
	TInt subs = 0, comp = 0;
	for (TInt i = 0; i < n; ++i)
		if (list[i].iId == gRegId)
			{ subs = list[i].iSubscribers; comp = list[i].iComposited; }
	const TBool first = subs && !gRegSubs;
	gRegSubs = subs;
	if (first)
		RegContent(TRect(gShownSize));		// a full picture for the first subscriber
	const TBool changed = !comp != !gRegComposited;
	gRegComposited = comp;
	ShowWin();
	if (changed && !comp)
		Tell(EPheWinActResize, gW, gH);		// no frame around it any more: the whole screen again
	}

static void RegAction(TInt aEvent)
	{
	if (PheWinActionId(aEvent) != gRegId)
		return;
	const TInt a = PheWinActionCode(aEvent);
	switch (a)
		{
	case EPheWinActFocus: case EPheWinActRaise:
		gGroup->SetOrdinalPosition(0);		// its window group has the keys
		gWs.Flush();
		break;
	case EPheWinActMinimise:
		gGroup->SetOrdinalPosition(-1);
		gWs.Flush();
		break;
	case EPheWinActResize:
		{
		TPheWinHints h;
		if (gReg.Hints(gRegId, h) == KErrNone && !h.iRequested.IsEmpty())
			Tell(a, Min(h.iRequested.Width(), gW), Min(h.iRequested.Height(), gH));
		break;
		}
	default:
		Tell(a);							// close, ping: the main loop's
		}
	}

static int SetupWs()
	{
	if (gWs.Connect() != KErrNone) return -1;
	gScreen = new CWsScreenDevice(gWs);
	if (!gScreen || gScreen->Construct() != KErrNone) return -2;
	if (gScreen->CreateContext(gGc) != KErrNone) return -3;
	gGroup = new RWindowGroup(gWs);
	if (gGroup->Construct(0x50484333, ETrue) != KErrNone) return -4;
	gGroup->EnableFocusChangeEvents();
	gWin = new RWindow(gWs);
	if (gWin->Construct(*gGroup, 0x50484334) != KErrNone) return -5;
	const TSize size = gScreen->SizeInPixels();
	gWin->SetExtent(TPoint(0, 0), size);
	gWin->SetBackgroundColor(KRgbBlack);
	gWin->PointerFilter(EPointerFilterMove | EPointerFilterDrag | EPointerFilterEnterExit, 0);   // moves without a button (a hover) are events too: toolkits track what is under the pointer
	gWin->SetVisible(EFalse);
	gWin->Activate();
	gBmp = new CFbsBitmap;
	if (!gBmp || gBmp->Create(size, EColor16MU) != KErrNone) return -6;
	gBmp->LockHeap();                       // the pixel memory stays at this address for the cairo surface (the bitmap is never compressed or moved here)
	gPixels = (unsigned char*)gBmp->DataAddress();
	gW = size.iWidth;
	gH = size.iHeight;
	gStride = gBmp->DataStride();
	memset(gPixels, 0, gStride * gH);		// (a new bitmap is white)
	return 0;
	}

static void* WsThread(void*)
	{
	CTrapCleanup* cleanup = CTrapCleanup::New();
	gHelperId = RThread().Id();
	const int err = SetupWs();
	pthread_mutex_lock(&gInitMutex);
	gInitErr = err;
	gInitDone = 1;
	pthread_cond_signal(&gInitCond);
	pthread_mutex_unlock(&gInitMutex);
	if (err != 0)
		return NULL;

	TRequestStatus redrawSt, eventSt, cmdSt;
	gWs.RedrawReady(&redrawSt);
	gWs.EventReady(&eventSt);
	gRegWatchSt = gRegActionSt = gRegPointerSt = KRequestPending;
	RProperty regRuns;					// a window manager may start after this program
	TRequestStatus regRunsSt;
	const TInt attached = regRuns.Attach(TUid::Uid(KPheWinRegPropertyCat), KPheWinRegPropertyUp);
	if (attached == KErrNone)
		regRuns.Subscribe(regRunsSt);
	else
		RDebug::Printf("[phegdkwin] the window registry's property: %d", attached);
	pthread_mutex_lock(&gMutex);
	cmdSt = KRequestPending;
	gCmdStPtr = &cmdSt;
	gHelperArmed = ETrue;
	pthread_mutex_unlock(&gMutex);
	for (;;)
		{
		User::WaitForAnyRequest();
		TBool any = EFalse;
		if (redrawSt != KRequestPending)
			{
			TWsRedrawEvent rev;
			gWs.GetRedraw(rev);
			const TRect r = rev.Rect();
			// a redraw request is answered right here, in the thread that owns the window, from the backing bitmap (so the region is valid again before we re-ask)
			if (r.Width() > 0 && r.Height() > 0)
				{
				Blit(r.iTl.iX, r.iTl.iY, r.Width(), r.Height());
				if (gRedraws++ < 3)
					RDebug::Printf("[phegdkwin] redraw request answered from the backing bitmap: %d,%d %dx%d", r.iTl.iX, r.iTl.iY, r.Width(), r.Height());
				}
			gWs.RedrawReady(&redrawSt);
			}
		if (eventSt != KRequestPending)
			{
			TWsEvent ev;
			gWs.GetEvent(ev);
			gWs.EventReady(&eventSt);
			PheWsEvent e;
			if (Translate(ev, e))
				{
				PushEv(e);
				any = ETrue;
				}
			}
		if (attached == KErrNone && regRunsSt != KRequestPending)
			{
			regRuns.Subscribe(regRunsSt);
			TInt runs = 0;
			if (regRuns.Get(runs) == KErrNone && runs && !gRegUp)
				RegUpdate();
			}
		if (gRegUp && gRegWatchSt != KRequestPending)
			{
			const TInt n = gRegWatchSt.Int();
			gRegWatchSt = KRequestPending;
			if (n < 0)
				RegGone();
			else
				{
				gReg.Watchers(n, gRegWatchSt);
				RegWatchers();
				}
			}
		if (gRegUp && gRegActionSt != KRequestPending)
			{
			const TInt a = gRegActionSt.Int();
			gRegActionSt = KRequestPending;
			if (a >= 0)
				{
				gReg.ActionNotify(gRegActionSt);
				RegAction(a);
				}
			}
		if (gRegUp && gRegPointerSt != KRequestPending)
			{
			const TInt r = gRegPointerSt.Int();
			const TPheWinPointer p = gRegPointer();
			gRegPointerSt = KRequestPending;
			if (r >= 0)
				{
				gReg.PointerNotify(gRegPointer, gRegPointerSt);
				PheWsEvent e;
				memset(&e, 0, sizeof(e));
				e.type = 2; e.x = p.iPos.iX; e.y = p.iPos.iY;
				e.ptype = p.iType == TRawEvent::EButton1Down ? TPointerEvent::EButton1Down : p.iType == TRawEvent::EButton1Up ? TPointerEvent::EButton1Up : TPointerEvent::EMove;
				PushEv(e);
				any = ETrue;
				}
			}
		if (any)
			Wake();
		if (cmdSt != KRequestPending)
			{
			// the main thread completed our command request: run every queued BitBlt, then re-arm (under the mutex, so no wake-up is lost)
			for (;;)
				{
				pthread_mutex_lock(&gMutex);
				if (gWished || gWishPong)
					{
					const TBool wished = gWished, pong = gWishPong;
					gWished = gWishPong = EFalse;
					gTitle = gWishTitle;
					gShownSize = gWishSize;
					pthread_mutex_unlock(&gMutex);
					if (wished)
						{
						ShowWin();
						RegUpdate();
						}
					if (pong && gRegId > 0)
						gReg.Pong(gRegId);
					continue;
					}
				if (gCmdHead == gCmdTail)
					{
					cmdSt = KRequestPending;
					gHelperArmed = ETrue;
					pthread_cond_broadcast(&gSyncCond);
					pthread_mutex_unlock(&gMutex);
					break;
					}
				const TCmd c = gCmdQ[gCmdHead];
				gCmdHead = (gCmdHead + 1) % 64;
				pthread_mutex_unlock(&gMutex);
				if (!gRegComposited)
					Blit(c.x, c.y, c.w, c.h);
				RegContent(TRect(TPoint(c.x, c.y), TSize(c.w, c.h)));
				}
			}
		}
	return NULL;
	}

extern "C" int phe_ws_init(unsigned char** aPixels, int* aW, int* aH, int* aStride)
	{
	if (pipe(gPipe) != 0) return -8;
	fcntl(gPipe[0], F_SETFL, O_NONBLOCK);
	pthread_t th;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, 0x20000);
	if (pthread_create(&th, &at, WsThread, NULL) != 0) return -9;
	pthread_mutex_lock(&gInitMutex);
	while (!gInitDone)
		pthread_cond_wait(&gInitCond, &gInitMutex);
	pthread_mutex_unlock(&gInitMutex);
	if (gInitErr != 0) return gInitErr;
	*aPixels = gPixels; *aW = gW; *aH = gH; *aStride = gStride;
	return 0;
	}

// main thread, gMutex held: the helper's command request is to be completed (Unlock does it), if it waits
static TRequestStatus* Disarm()
	{
	if (!gHelperArmed)
		return NULL;
	gHelperArmed = EFalse;
	return gCmdStPtr;
	}

static void Unlock(TRequestStatus* aWake)
	{
	pthread_mutex_unlock(&gMutex);
	RThread helper;
	if (aWake && helper.Open(gHelperId) == KErrNone)
		{
		helper.RequestComplete(aWake, KErrNone);
		helper.Close();
		}
	}

// main thread: the program's window for a window manager: its title (UTF-8) and size; 0 x 0 = it shows none
extern "C" void phe_ws_window(const char* aTitle, int aW, int aH)
	{
	pthread_mutex_lock(&gMutex);
	const TPtrC8 t((const TUint8*)aTitle);
	if (CnvUtfConverter::ConvertToUnicodeFromUtf8(gWishTitle, t.Left(gWishTitle.MaxLength())) < 0)
		gWishTitle.Zero();
	gWishSize.SetSize(aW, aH);
	gWished = ETrue;
	Unlock(Disarm());
	}

extern "C" void phe_ws_pong(void)
	{
	pthread_mutex_lock(&gMutex);
	gWishPong = ETrue;
	Unlock(Disarm());
	}

// main thread: queue a BitBlt of the rectangle and wake the WSERV thread
extern "C" void phe_ws_present(int aX, int aY, int aW, int aH)
	{
	pthread_mutex_lock(&gMutex);
	const int next = (gCmdTail + 1) % 64;
	if (next != gCmdHead)
		{
		gCmdQ[gCmdTail].x = aX; gCmdQ[gCmdTail].y = aY; gCmdQ[gCmdTail].w = aW; gCmdQ[gCmdTail].h = aH;
		gCmdTail = next;
		}
	Unlock(Disarm());
	}

extern "C" int phe_ws_poll(PheWsEvent* aEv)
	{
	int got = 0;
	pthread_mutex_lock(&gMutex);
	if (gEvHead != gEvTail)
		{
		*aEv = gEvQ[gEvHead];
		gEvHead = (gEvHead + 1) % KQ;
		got = 1;
		}
	pthread_mutex_unlock(&gMutex);
	return got;
	}

extern "C" int phe_ws_pending(void)
	{
	pthread_mutex_lock(&gMutex);
	const int p = gEvHead != gEvTail;
	pthread_mutex_unlock(&gMutex);
	return p;
	}

extern "C" int phe_ws_wake_fd(void)
	{
	return gPipe[0];
	}

// returns when every BitBlt queued so far has been executed by the WSERV thread (gdk_display_sync)
extern "C" void phe_ws_sync(void)
	{
	pthread_mutex_lock(&gMutex);
	while (gCmdHead != gCmdTail || !gHelperArmed)
		pthread_cond_wait(&gSyncCond, &gMutex);
	pthread_mutex_unlock(&gMutex);
	gWs.Flush();                          // (the helper owns the session: Flush is only a request to the server and is safe here)
	}

// gdk_display_beep / gdk_window_beep: the device beeper
extern "C" void phe_ws_beep(void)
	{
	User::Beep(880, 100000);
	}
