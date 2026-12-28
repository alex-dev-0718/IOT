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

CString W(const std::string& s)
{
	return CString(CA2W(s.c_str(), CP_UTF8));
}

std::string U8(const CString& s)
{
	return std::string(CW2A(s, CP_UTF8));
}

} // namespace

BEGIN_MESSAGE_MAP(CConsoleDlg, CDialogEx)
	ON_BN_CLICKED(IDC_CONSOLE_SEND, &CConsoleDlg::OnSend)
	ON_WM_SIZE()
	ON_WM_GETMINMAXINFO()
	ON_WM_DESTROY()
	ON_MESSAGE(WM_APP_CONSOLE_TEXT, &CConsoleDlg::OnConsoleText)
	ON_MESSAGE(WM_APP_CONSOLE_STATUS, &CConsoleDlg::OnConsoleStatus)
END_MESSAGE_MAP()

CConsoleDlg* CConsoleDlg::Open(CWnd* parent, const std::string& deviceId, const std::string& tag, const ConsoleConnection& conn)
{
	CConsoleDlg* dlg = new CConsoleDlg(deviceId, tag, conn);
	if (!dlg->Create(IDD_CONSOLE, CWnd::GetDesktopWindow())) {
		delete dlg;
		return nullptr;
	}
	(void)parent;
	dlg->ShowWindow(SW_SHOW);
	return dlg;
}

CConsoleDlg::CConsoleDlg(const std::string& deviceId, const std::string& tag, const ConsoleConnection& conn)
	: CDialogEx(IDD_CONSOLE, nullptr), m_deviceId(deviceId), m_tag(tag), m_conn(conn)
{
}

CConsoleDlg::~CConsoleDlg() = default;

BOOL CConsoleDlg::OnInitDialog()
{
	CDialogEx::OnInitDialog();
	SetIcon(AfxGetApp()->LoadIcon(IDR_MAINFRAME), TRUE);
	m_output.SubclassDlgItem(IDC_CONSOLE_OUT, this);
	m_output.SetLimitText(0);
	m_font.CreatePointFont(95, L"Consolas");
	m_output.SetFont(&m_font);
	GetDlgItem(IDC_CONSOLE_CMD)->SetFont(&m_font);
	CString title = L"Device console - " + W(m_deviceId);
	if (!m_tag.empty()) title += L" (" + W(m_tag) + L")";
	SetWindowText(title);
	m_layoutReady = true;
	Layout();
	m_thread = std::thread([this] { Worker(); });
	GetDlgItem(IDC_CONSOLE_CMD)->SetFocus();
	return FALSE;
}

void CConsoleDlg::OnOK()
{
	OnSend();   // Enter sends the command
}

void CConsoleDlg::OnCancel()
{
	DestroyWindow();   // modeless: Esc / close button
}

void CConsoleDlg::OnDestroy()
{
	m_quit = true;
	m_cv.notify_all();
	if (m_thread.joinable()) m_thread.join();
	MSG msg;
	while (::PeekMessage(&msg, m_hWnd, WM_APP_CONSOLE_TEXT, WM_APP_CONSOLE_STATUS, PM_REMOVE))
		delete reinterpret_cast<CString*>(msg.lParam);
	CDialogEx::OnDestroy();
}

void CConsoleDlg::PostNcDestroy()
{
	CDialogEx::PostNcDestroy();
	delete this;
}

BOOL CConsoleDlg::PreTranslateMessage(MSG* pMsg)
{
	// Up/Down in the command box browse the command history
	if (pMsg->message == WM_KEYDOWN && pMsg->hwnd == GetDlgItem(IDC_CONSOLE_CMD)->GetSafeHwnd() &&
		(pMsg->wParam == VK_UP || pMsg->wParam == VK_DOWN) && !m_history.empty()) {
		int count = static_cast<int>(m_history.size());
		m_historyPos = pMsg->wParam == VK_UP ? (std::max)(0, m_historyPos - 1) : (std::min)(count, m_historyPos + 1);
		SetDlgItemText(IDC_CONSOLE_CMD, m_historyPos < count ? m_history[m_historyPos] : CString());
		static_cast<CEdit*>(GetDlgItem(IDC_CONSOLE_CMD))->SetSel(-1, -1);
		return TRUE;
	}
	return CDialogEx::PreTranslateMessage(pMsg);
}

void CConsoleDlg::OnSend()
{
	CString cmd;
	GetDlgItemText(IDC_CONSOLE_CMD, cmd);
	cmd.Trim();
	if (cmd.IsEmpty()) return;
	SetDlgItemText(IDC_CONSOLE_CMD, L"");
	if (m_history.empty() || m_history.back() != cmd) m_history.push_back(cmd);
	m_historyPos = static_cast<int>(m_history.size());
	if (cmd.CompareNoCase(L"clear") == 0 || cmd.CompareNoCase(L"cls") == 0) {
		m_output.SetWindowText(L"");
		return;
	}
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_pending.push_back(U8(cmd));
	}
	m_cv.notify_one();
}

void CConsoleDlg::Post(UINT msg, const CString& text)
{
	CString* p = new CString(text);
	if (!::PostMessage(m_hWnd, msg, 0, reinterpret_cast<LPARAM>(p))) delete p;
}

// Network thread: opens the console session, polls output, sends queued commands.
void CConsoleDlg::Worker()
{
	ManagerClient client;
	client.Configure(m_conn.servers, m_conn.key, m_conn.insecure);
	client.SetKnownServers(m_conn.knownServers);
	std::string err;
	long long lastId = 0;
	bool opened = false;
	int lastOnline = -1;          // unknown until the first read
	int failures = 0;

	while (!m_quit) {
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

		std::vector<std::string> commands;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			commands.assign(m_pending.begin(), m_pending.end());
			m_pending.clear();
		}
		for (const auto& c : commands) {
			if (!client.ConsoleSend(m_deviceId, c, err)) Post(WM_APP_CONSOLE_TEXT, L"[manager] send failed: " + W(err));
		}

		std::vector<ManagerClient::ConsoleLine> lines;
		bool online = false;
		if (client.ConsoleRead(m_deviceId, lastId, lines, online, err)) {
			failures = 0;
			if (!lines.empty()) {
				CString text;
				for (const auto& l : lines) {
					text += W(l.text) + L"\r\n";
					lastId = (std::max)(lastId, l.id);
				}
				Post(WM_APP_CONSOLE_TEXT, text);
			}
			if (static_cast<int>(online) != lastOnline) {
				Post(WM_APP_CONSOLE_STATUS, online ? L"Device online - console connected via " + W(client.ServerUrl())
												   : CString(L"Device is offline - output resumes when it reconnects"));
				lastOnline = static_cast<int>(online);
			}
		} else if (++failures == 1) {
			Post(WM_APP_CONSOLE_STATUS, L"Connection problem: " + W(err) + L" (retrying)");
		}

		std::unique_lock<std::mutex> lock(m_mutex);
		m_cv.wait_for(lock, std::chrono::milliseconds(700), [this] { return m_quit.load() || !m_pending.empty(); });
	}
}

LRESULT CConsoleDlg::OnConsoleText(WPARAM, LPARAM lParam)
{
	std::unique_ptr<CString> text(reinterpret_cast<CString*>(lParam));
	if (m_output.GetWindowTextLength() > 400000) {          // keep the window responsive
		CString all;
		m_output.GetWindowText(all);
		m_output.SetWindowText(all.Mid(all.GetLength() / 2));
	}
	int end = m_output.GetWindowTextLength();
	m_output.SetSel(end, end);
	m_output.ReplaceSel(*text);
	m_output.LineScroll(m_output.GetLineCount());
	return 0;
}

LRESULT CConsoleDlg::OnConsoleStatus(WPARAM, LPARAM lParam)
{
	std::unique_ptr<CString> text(reinterpret_cast<CString*>(lParam));
	SetDlgItemText(IDC_CONSOLE_STATUS, *text);
	return 0;
}

void CConsoleDlg::Layout()
{
	if (!m_layoutReady) return;
	CRect rc;
	GetClientRect(&rc);
	CRect unit(0, 0, 7, 14);                  // dialog units -> pixels
	MapDialogRect(&unit);
	int m = unit.Width(), rowH = unit.Height(), btnW = MulDiv(m, 50, 7);
	GetDlgItem(IDC_CONSOLE_STATUS)->MoveWindow(m, m, rc.Width() - 2 * m, rowH);
	int cmdTop = rc.bottom - m - rowH;
	m_output.MoveWindow(m, m + rowH + 4, rc.Width() - 2 * m, cmdTop - (m + rowH + 4) - 6);
	GetDlgItem(IDC_CONSOLE_CMD)->MoveWindow(m, cmdTop, rc.Width() - 3 * m - btnW, rowH);
	GetDlgItem(IDC_CONSOLE_SEND)->MoveWindow(rc.Width() - m - btnW, cmdTop, btnW, rowH);
}

void CConsoleDlg::OnSize(UINT nType, int cx, int cy)
{
	CDialogEx::OnSize(nType, cx, cy);
	if (nType != SIZE_MINIMIZED) Layout();
}

void CConsoleDlg::OnGetMinMaxInfo(MINMAXINFO* lpMMI)
{
	lpMMI->ptMinTrackSize.x = 420;
	lpMMI->ptMinTrackSize.y = 260;
	CDialogEx::OnGetMinMaxInfo(lpMMI);
}
