// ConsoleDlg.cpp : see ConsoleDlg.h
#include "pch.h"
#include "framework.h"
#include "resource.h"
#include "afxdialogex.h"
#include "ConsoleDlg.h"
#include "ManagerClient.h"

#ifdef _DEBUG
#define new DEBUG_NEW
#endif

namespace {

// Converts a UTF-8 std::string (server/network data) to a UTF-16 CString for the UI.
CString W(const std::string& s)
{
	return CString(CA2W(s.c_str(), CP_UTF8));
}

// Converts a UTF-16 CString (user input) to a UTF-8 std::string for the network.
std::string U8(const CString& s)
{
	return std::string(CW2A(s, CP_UTF8));
}

} // namespace

// Routes the Send button, sizing, destruction and the worker's private messages to handlers.
BEGIN_MESSAGE_MAP(CConsoleDlg, CDialogEx)
	ON_BN_CLICKED(IDC_CONSOLE_SEND, &CConsoleDlg::OnSend)
	ON_WM_SIZE()
	ON_WM_GETMINMAXINFO()
	ON_WM_DESTROY()
	ON_MESSAGE(WM_APP_CONSOLE_TEXT, &CConsoleDlg::OnConsoleText)
	ON_MESSAGE(WM_APP_CONSOLE_STATUS, &CConsoleDlg::OnConsoleStatus)
END_MESSAGE_MAP()

// Creates and shows a self-deleting console window (UI thread); nullptr on failure.
CConsoleDlg* CConsoleDlg::Open(CWnd* parent, const std::string& deviceId, const std::string& tag, const ConsoleConnection& conn)
{
	CConsoleDlg* dlg = new CConsoleDlg(deviceId, tag, conn);
	// Owned by the desktop, not the main window, so it gets its own taskbar entry and is not
	// minimized/hidden together with the main window.
	if (!dlg->Create(IDD_CONSOLE, CWnd::GetDesktopWindow())) {
		// no window was created, so PostNcDestroy will not run: delete manually
		delete dlg;
		return nullptr;
	}
	(void)parent;
	dlg->ShowWindow(SW_SHOW);
	return dlg;
}

// Copies device and connection data; no window yet.
CConsoleDlg::CConsoleDlg(const std::string& deviceId, const std::string& tag, const ConsoleConnection& conn)
	: CDialogEx(IDD_CONSOLE, nullptr), m_deviceId(deviceId), m_tag(tag), m_conn(conn)
{
}

// Default destructor (thread already joined in OnDestroy).
CConsoleDlg::~CConsoleDlg() = default;

// Initializes controls and starts the worker thread (UI thread).
BOOL CConsoleDlg::OnInitDialog()
{
	CDialogEx::OnInitDialog();
	SetIcon(AfxGetApp()->LoadIcon(IDR_MAINFRAME), TRUE);
	m_output.SubclassDlgItem(IDC_CONSOLE_OUT, this);
	m_output.SetLimitText(0);   // 0 = maximum size instead of the 30000-character default
	m_font.CreatePointFont(95, L"Consolas");   // 9.5 pt monospaced font
	m_output.SetFont(&m_font);
	GetDlgItem(IDC_CONSOLE_CMD)->SetFont(&m_font);
	CString title = L"Device console - " + W(m_deviceId);   // "Device console - <id> (<tag>)"
	if (!m_tag.empty()) title += L" (" + W(m_tag) + L")";
	SetWindowText(title);
	m_layoutReady = true;
	Layout();
	// Start networking only now that m_hWnd exists, because the worker posts messages to it.
	m_thread = std::thread([this] { Worker(); });
	GetDlgItem(IDC_CONSOLE_CMD)->SetFocus();
	return FALSE;
}

// Enter key: send instead of closing.
void CConsoleDlg::OnOK()
{
	OnSend();   // Enter sends the command
}

// Esc / close: destroy the modeless window.
void CConsoleDlg::OnCancel()
{
	DestroyWindow();   // modeless: Esc / close button
}

// Stops the worker thread and frees queued message payloads (UI thread).
void CConsoleDlg::OnDestroy()
{
	// Signal the worker and wake it from its wait; join waits for any in-flight HTTP request.
	m_quit = true;
	m_cv.notify_all();
	if (m_thread.joinable()) m_thread.join();
	// The worker may have posted messages that were never handled; their CString payloads
	// would leak, so remove them from the queue and delete them.
	MSG msg;
	while (::PeekMessage(&msg, m_hWnd, WM_APP_CONSOLE_TEXT, WM_APP_CONSOLE_STATUS, PM_REMOVE))
		delete reinterpret_cast<CString*>(msg.lParam);
	CDialogEx::OnDestroy();
}

// Final cleanup after the window is destroyed: the object deletes itself.
void CConsoleDlg::PostNcDestroy()
{
	CDialogEx::PostNcDestroy();
	delete this;   // nothing may touch members after this line
}

// Intercepts Up/Down in the command box for history browsing (UI thread).
BOOL CConsoleDlg::PreTranslateMessage(MSG* pMsg)
{
	// Up/Down in the command box browse the command history
	if (pMsg->message == WM_KEYDOWN && pMsg->hwnd == GetDlgItem(IDC_CONSOLE_CMD)->GetSafeHwnd() &&
		(pMsg->wParam == VK_UP || pMsg->wParam == VK_DOWN) && !m_history.empty()) {
		int count = static_cast<int>(m_history.size());   // number of history entries
		// Up moves to older entries (stops at 0); Down moves to newer ones and finally to
		// position count, which shows an empty command line.
		m_historyPos = pMsg->wParam == VK_UP ? (std::max)(0, m_historyPos - 1) : (std::min)(count, m_historyPos + 1);
		SetDlgItemText(IDC_CONSOLE_CMD, m_historyPos < count ? m_history[m_historyPos] : CString());
		static_cast<CEdit*>(GetDlgItem(IDC_CONSOLE_CMD))->SetSel(-1, -1);   // caret to the end, nothing selected
		return TRUE;   // consumed: the edit control must not see the arrow key
	}
	return CDialogEx::PreTranslateMessage(pMsg);
}

// Queues the typed command for the worker, or clears the output for clear/cls (UI thread).
void CConsoleDlg::OnSend()
{
	CString cmd;   // command text typed by the user, trimmed
	GetDlgItemText(IDC_CONSOLE_CMD, cmd);
	cmd.Trim();
	if (cmd.IsEmpty()) return;
	SetDlgItemText(IDC_CONSOLE_CMD, L"");
	// remember the command (skip an immediate repeat) and reset browsing to the empty line
	if (m_history.empty() || m_history.back() != cmd) m_history.push_back(cmd);
	m_historyPos = static_cast<int>(m_history.size());
	// clear/cls only clear this window locally and are not sent to the device
	if (cmd.CompareNoCase(L"clear") == 0 || cmd.CompareNoCase(L"cls") == 0) {
		m_output.SetWindowText(L"");
		return;
	}
	// hand the command to the worker thread (stored as UTF-8)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_pending.push_back(U8(cmd));
	}
	m_cv.notify_one();   // wake the worker so the command is sent without waiting for the poll interval
}

// Posts a heap copy of text to the window (any thread); the receiver deletes it.
void CConsoleDlg::Post(UINT msg, const CString& text)
{
	CString* p = new CString(text);   // ownership passes to the message handler
	if (!::PostMessage(m_hWnd, msg, 0, reinterpret_cast<LPARAM>(p))) delete p;
}

// Network thread: opens the console session, polls output, sends queued commands.
void CConsoleDlg::Worker()
{
	ManagerClient client;   // private client: ManagerClient is not thread-safe, so not shared with the main window
	client.Configure(m_conn.servers, m_conn.key, m_conn.insecure);
	client.SetKnownServers(m_conn.knownServers);
	std::string err;              // error text of the last failed request
	long long lastId = 0;         // id of the newest console line already shown (read cursor)
	bool opened = false;          // console session successfully opened on the server
	int lastOnline = -1;          // unknown until the first read
	int failures = 0;             // consecutive failed reads; only the first one is reported

	// Worker loop: (1) open the session if needed, (2) send queued commands, (3) poll new output,
	// (4) sleep ~700 ms or until a command is queued / quit is requested.
	while (!m_quit) {
		// Step 1: open the console session; on failure retry every 3 s (wakes early on quit).
		if (!opened) {
			Post(WM_APP_CONSOLE_STATUS, L"Opening console session...");
			if (client.ConsoleOpen(m_deviceId, lastId, err)) {
				opened = true;
				// show recent output already stored on the server (the device sends its last lines on connect)
				lastId = (std::max)(0LL, lastId - 200);
				Post(WM_APP_CONSOLE_STATUS, L"Console session open via " + W(client.ServerUrl()) +
					L" - waiting for the device (it joins on its next heartbeat)");
			} else {
				Post(WM_APP_CONSOLE_STATUS, L"Cannot open console: " + W(err));
				std::unique_lock<std::mutex> lock(m_mutex);
				m_cv.wait_for(lock, std::chrono::seconds(3), [this] { return m_quit.load(); });
				continue;
			}
		}

		// Step 2: take all queued commands under the lock, then send them without holding it
		// so the UI thread is never blocked by network I/O.
		std::vector<std::string> commands;   // local copy of m_pending
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			commands.assign(m_pending.begin(), m_pending.end());
			m_pending.clear();
		}
		for (const auto& c : commands) {
			if (!client.ConsoleSend(m_deviceId, c, err)) Post(WM_APP_CONSOLE_TEXT, L"[manager] send failed: " + W(err));
		}

		// Step 3: fetch output newer than lastId and report online/offline changes.
		std::vector<ManagerClient::ConsoleLine> lines;   // new output lines from the server
		bool online = false;                             // device online flag from the same reply
		if (client.ConsoleRead(m_deviceId, lastId, lines, online, err)) {
			failures = 0;
			if (!lines.empty()) {
				// join all lines into one message to keep the number of UI updates low
				CString text;
				for (const auto& l : lines) {
					text += W(l.text) + L"\r\n";
					lastId = (std::max)(lastId, l.id);
				}
				Post(WM_APP_CONSOLE_TEXT, text);
			}
			// only post the status when it changes, so the status line does not flicker
			if (static_cast<int>(online) != lastOnline) {
				Post(WM_APP_CONSOLE_STATUS, online ? L"Device online - console connected via " + W(client.ServerUrl())
												   : CString(L"Device is offline - output resumes when it reconnects"));
				lastOnline = static_cast<int>(online);
			}
		} else if (++failures == 1) {   // read failed: report once per outage, keep retrying silently
			Post(WM_APP_CONSOLE_STATUS, L"Connection problem: " + W(err) + L" (retrying)");
		}

		// Step 4: poll interval; returns early when a command is queued or the window closes.
		std::unique_lock<std::mutex> lock(m_mutex);
		m_cv.wait_for(lock, std::chrono::milliseconds(700), [this] { return m_quit.load() || !m_pending.empty(); });
	}
}

// Appends posted output text and scrolls to the end (UI thread).
LRESULT CConsoleDlg::OnConsoleText(WPARAM, LPARAM lParam)
{
	std::unique_ptr<CString> text(reinterpret_cast<CString*>(lParam));   // takes ownership of the posted string
	// Over ~400,000 characters the oldest half of the text is dropped.
	if (m_output.GetWindowTextLength() > 400000) {          // keep the window responsive
		CString all;
		m_output.GetWindowText(all);
		m_output.SetWindowText(all.Mid(all.GetLength() / 2));
	}
	// append by replacing an empty selection at the end (much faster than resetting all text)
	int end = m_output.GetWindowTextLength();
	m_output.SetSel(end, end);
	m_output.ReplaceSel(*text);
	m_output.LineScroll(m_output.GetLineCount());
	return 0;
}

// Shows posted status text in the status line (UI thread).
LRESULT CConsoleDlg::OnConsoleStatus(WPARAM, LPARAM lParam)
{
	std::unique_ptr<CString> text(reinterpret_cast<CString*>(lParam));   // takes ownership of the posted string
	SetDlgItemText(IDC_CONSOLE_STATUS, *text);
	return 0;
}

// Lays out the controls for the current client size (UI thread).
void CConsoleDlg::Layout()
{
	if (!m_layoutReady) return;
	CRect rc;   // client area in pixels
	GetClientRect(&rc);
	CRect unit(0, 0, 7, 14);                  // dialog units -> pixels
	MapDialogRect(&unit);
	// m: margin (7 DLU), rowH: height of a text row (14 DLU), btnW: Send button width (50 DLU)
	int m = unit.Width(), rowH = unit.Height(), btnW = MulDiv(m, 50, 7);
	// status line on top, command row at the bottom, output box fills the space between
	GetDlgItem(IDC_CONSOLE_STATUS)->MoveWindow(m, m, rc.Width() - 2 * m, rowH);
	int cmdTop = rc.bottom - m - rowH;   // y of the command box / Send button
	m_output.MoveWindow(m, m + rowH + 4, rc.Width() - 2 * m, cmdTop - (m + rowH + 4) - 6);
	GetDlgItem(IDC_CONSOLE_CMD)->MoveWindow(m, cmdTop, rc.Width() - 3 * m - btnW, rowH);
	GetDlgItem(IDC_CONSOLE_SEND)->MoveWindow(rc.Width() - m - btnW, cmdTop, btnW, rowH);
}

// Re-layouts on resize (skipped while minimized).
void CConsoleDlg::OnSize(UINT nType, int cx, int cy)
{
	CDialogEx::OnSize(nType, cx, cy);
	if (nType != SIZE_MINIMIZED) Layout();
}

// Sets the minimum tracking size of the window.
void CConsoleDlg::OnGetMinMaxInfo(MINMAXINFO* lpMMI)
{
	lpMMI->ptMinTrackSize.x = 420;
	lpMMI->ptMinTrackSize.y = 260;
	CDialogEx::OnGetMinMaxInfo(lpMMI);
}
