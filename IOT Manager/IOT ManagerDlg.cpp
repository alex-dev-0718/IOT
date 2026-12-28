
// IOT ManagerDlg.cpp : implementation file
//

#include "pch.h"
#include "framework.h"
#include "IOT Manager.h"
#include "IOT ManagerDlg.h"
#include "afxdialogex.h"
#include "ConsoleDlg.h"
#include "UpgradeDlg.h"
#include "../Common/IotBinary.h"
#include <map>

#include <algorithm>
#include <memory>
#include <wincrypt.h>
#pragma comment(lib, "crypt32.lib")

#ifdef _DEBUG
#define new DEBUG_NEW
#endif


// CAboutDlg dialog used for App About

class CAboutDlg : public CDialogEx
{
public:
	CAboutDlg();

// Dialog Data
#ifdef AFX_DESIGN_TIME
	enum { IDD = IDD_ABOUTBOX };
#endif

	protected:
	virtual void DoDataExchange(CDataExchange* pDX);    // DDX/DDV support

// Implementation
protected:
	DECLARE_MESSAGE_MAP()
};

CAboutDlg::CAboutDlg() : CDialogEx(IDD_ABOUTBOX)
{
}

void CAboutDlg::DoDataExchange(CDataExchange* pDX)
{
	CDialogEx::DoDataExchange(pDX);
}

BEGIN_MESSAGE_MAP(CAboutDlg, CDialogEx)
END_MESSAGE_MAP()


// helpers

// Threading model of this file:
//  - Message handlers and all methods touching MFC controls, m_db or m_devices run on the UI thread.
//  - Network calls (m_client) run on a single worker thread: the UI queues lambdas with PostJob.
//    Those lambdas must NOT touch MFC controls; they report back with PostLog (WM_APP_LOG) or by
//    posting WM_APP_DEVICES, which the UI thread handles in OnLogMessage / OnDevicesResult.
//  - Lambdas capture copies of the data they need (ids, strings, file bytes), never UI state.

namespace {

const UINT_PTR kRefreshTimer = 1;   // timer id for the periodic device-list refresh
const UINT kRefreshMs = 2000;       // refresh interval in ms (slowed to every 5th tick while failing, see OnTimer)
const ULONGLONG kMaxFirmwareBytes = 32ull * 1024 * 1024;   // upload size limit for firmware and plugin files (32 MB)

// Column indexes of the device list control (must match the InsertColumn order in OnInitDialog
// and the cols[] array in FillRow).
enum Column { ColId, ColStatus, ColIp, ColTag, ColFirmware, ColFwStatus, ColPlugins, ColLastSeen, ColVoltage, ColCurrent, ColParams, ColAlarms, ColPlatform, ColServer };

// Converts a UTF-8 std::string (protocol/DB encoding) to a UTF-16 CString for the UI.
CString W(const std::string& s)
{
	return CString(CA2W(s.c_str(), CP_UTF8));
}

// Converts a UTF-16 CString from the UI to a UTF-8 std::string.
std::string U8(const CString& s)
{
	return std::string(CW2A(s, CP_UTF8));
}

// Per-user DPAPI encryption so the manager key is not stored in clear text in the local DB.
// Returns the encrypted blob as single-line Base64, or an empty string on failure.
// Only the same Windows user on the same machine can decrypt it (Unprotect).
std::string Protect(const std::string& plain)
{
	DATA_BLOB in{ static_cast<DWORD>(plain.size()), reinterpret_cast<BYTE*>(const_cast<char*>(plain.data())) }, out{};
	if (!CryptProtectData(&in, L"IOTManager", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return std::string();
	// first call only computes the Base64 length, second call writes the text
	DWORD len = 0;
	CryptBinaryToStringA(out.pbData, out.cbData, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &len);
	std::string b64(len, '\0');
	CryptBinaryToStringA(out.pbData, out.cbData, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, &b64[0], &len);
	b64.resize(len);
	LocalFree(out.pbData);
	return b64;
}

// Reverses Protect: decodes the Base64 text and decrypts it with DPAPI.
// Returns the plain key, or an empty string if the input is empty/invalid or was
// encrypted by another user or machine.
std::string Unprotect(const std::string& b64)
{
	DWORD len = 0;
	if (b64.empty() || !CryptStringToBinaryA(b64.c_str(), 0, CRYPT_STRING_BASE64, nullptr, &len, nullptr, nullptr)) return std::string();
	std::string bin(len, '\0');
	CryptStringToBinaryA(b64.c_str(), 0, CRYPT_STRING_BASE64, reinterpret_cast<BYTE*>(&bin[0]), &len, nullptr, nullptr);
	DATA_BLOB in{ len, reinterpret_cast<BYTE*>(&bin[0]) }, out{};
	if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return std::string();
	std::string plain(reinterpret_cast<char*>(out.pbData), out.cbData);
	LocalFree(out.pbData);
	return plain;
}

// Builds the text of the "Plugins" column from a device's plugin states, e.g.
// "temp_sensor 1.0.0 running [temperature_c=22.9 humidity_pct=44.1]; gps 0.3 downloading 40%"
// Adds progress for busy plugins, the error message for failed ones and the telemetry
// key/value pairs for running ones. Returns "-" if there are no plugins.
CString FormatPlugins(const std::vector<PluginState>& plugins)
{
	CString out;
	for (const auto& p : plugins) {
		if (!out.IsEmpty()) out += L"; ";
		out += W(p.name + " " + p.version + " " + p.status);
		if (p.Busy() && p.status != "pending") out.AppendFormat(L" %d%%", p.progress);
		if ((p.status == "failed" || p.status == "error") && !p.message.empty()) out += L" (" + W(p.message) + L")";
		mj::Value t;
		if (p.status == "running" && mj::Value::parse(p.telemetryJson, t) && t.size() > 0) {
			CString kv;
			for (const auto& m : t.members()) {
				if (!kv.IsEmpty()) kv += L" ";
				kv += W(m.first + "=" + m.second.asString());
			}
			out += L" [" + kv + L"]";
		}
	}
	return out.IsEmpty() ? CString(L"-") : out;
}

// Checks a plugin name (derived from the file name): 1-64 chars, starts with a letter or
// digit, then only letters, digits, '_', '.' or '-'. Mirrors the server-side validation.
bool ValidPluginName(const std::string& n)
{
	if (n.empty() || n.size() > 64 || !isalnum(static_cast<unsigned char>(n[0]))) return false;
	for (unsigned char c : n)
		if (!isalnum(c) && c != '_' && c != '.' && c != '-') return false;
	return true;
}

// Splits the "servers" edit box text into UTF-8 server URLs. Entries may be separated by
// new lines, commas, semicolons or spaces; empty entries are skipped.
std::vector<std::string> SplitServers(const CString& text)
{
	std::vector<std::string> out;
	int pos = 0;
	CString token = text.Tokenize(L"\r\n,; ", pos);
	while (!token.IsEmpty()) {
		out.push_back(U8(token));
		token = text.Tokenize(L"\r\n,; ", pos);
	}
	return out;
}

} // namespace

// CIOTManagerDlg dialog

CIOTManagerDlg::CIOTManagerDlg(CWnd* pParent /*=nullptr*/)
	: CDialogEx(IDD_IOT_MANAGER_DIALOG, pParent)
{
	m_hIcon = AfxGetApp()->LoadIcon(IDR_MAINFRAME);
}

// Binds the member control objects to the dialog template controls.
void CIOTManagerDlg::DoDataExchange(CDataExchange* pDX)
{
	CDialogEx::DoDataExchange(pDX);
	DDX_Control(pDX, IDC_LIST_DEVICES, m_list);
	DDX_Control(pDX, IDC_LIST_LOG, m_log);
	DDX_Control(pDX, IDC_PROGRESS_FW, m_progress);
	DDX_Control(pDX, IDC_COMBO_PLUGIN, m_pluginCombo);
}

// Maps window messages, button clicks and the worker's WM_APP_* messages to handlers.
BEGIN_MESSAGE_MAP(CIOTManagerDlg, CDialogEx)
	ON_WM_SYSCOMMAND()
	ON_WM_PAINT()
	ON_WM_QUERYDRAGICON()
	ON_WM_DESTROY()
	ON_WM_TIMER()
	ON_WM_SIZE()
	ON_WM_GETMINMAXINFO()
	ON_BN_CLICKED(IDC_BTN_CONNECT, &CIOTManagerDlg::OnBnClickedConnect)
	ON_BN_CLICKED(IDC_BTN_REFRESH, &CIOTManagerDlg::OnBnClickedRefresh)
	ON_BN_CLICKED(IDC_BTN_SETTAG, &CIOTManagerDlg::OnBnClickedSetTag)
	ON_BN_CLICKED(IDC_BTN_UPGRADE, &CIOTManagerDlg::OnBnClickedUpgrade)
	ON_BN_CLICKED(IDC_BTN_UNINSTALL, &CIOTManagerDlg::OnBnClickedUninstall)
	ON_BN_CLICKED(IDC_BTN_DELETE, &CIOTManagerDlg::OnBnClickedDelete)
	ON_BN_CLICKED(IDC_BTN_SAVE_LOCAL, &CIOTManagerDlg::OnBnClickedSaveLocal)
	ON_BN_CLICKED(IDC_BTN_LOAD_LOCAL, &CIOTManagerDlg::OnBnClickedLoadLocal)
	ON_BN_CLICKED(IDC_BTN_INSTALL_PLUGIN, &CIOTManagerDlg::OnBnClickedInstallPlugin)
	ON_BN_CLICKED(IDC_BTN_REMOVE_PLUGIN, &CIOTManagerDlg::OnBnClickedRemovePlugin)
	ON_BN_CLICKED(IDC_BTN_CONSOLE, &CIOTManagerDlg::OnBnClickedConsole)
	ON_NOTIFY(LVN_ITEMCHANGED, IDC_LIST_DEVICES, &CIOTManagerDlg::OnListItemChanged)
	ON_MESSAGE(WM_APP_DEVICES, &CIOTManagerDlg::OnDevicesResult)
	ON_MESSAGE(WM_APP_LOG, &CIOTManagerDlg::OnLogMessage)
END_MESSAGE_MAP()


// CIOTManagerDlg message handlers

// Dialog initialization (UI thread): sets up the list columns and resize anchors, opens the
// local DB and shows the cached devices, loads settings, starts the worker thread and the
// refresh timer, and queues the automatic server discovery/connection.
BOOL CIOTManagerDlg::OnInitDialog()
{
	CDialogEx::OnInitDialog();

	// Add "About..." menu item to system menu.

	// IDM_ABOUTBOX must be in the system command range.
	ASSERT((IDM_ABOUTBOX & 0xFFF0) == IDM_ABOUTBOX);
	ASSERT(IDM_ABOUTBOX < 0xF000);

	CMenu* pSysMenu = GetSystemMenu(FALSE);
	if (pSysMenu != nullptr)
	{
		BOOL bNameValid;
		CString strAboutMenu;
		bNameValid = strAboutMenu.LoadString(IDS_ABOUTBOX);
		ASSERT(bNameValid);
		if (!strAboutMenu.IsEmpty())
		{
			pSysMenu->AppendMenu(MF_SEPARATOR);
			pSysMenu->AppendMenu(MF_STRING, IDM_ABOUTBOX, strAboutMenu);
		}
	}

	// Set the icon for this dialog.  The framework does this automatically
	//  when the application's main window is not a dialog
	SetIcon(m_hIcon, TRUE);			// Set big icon
	SetIcon(m_hIcon, FALSE);		// Set small icon

	// device list columns (indexes = enum Column)
	m_list.SetExtendedStyle(LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER);
	m_list.InsertColumn(ColId, L"Device ID", LVCFMT_LEFT, 130);
	m_list.InsertColumn(ColStatus, L"Status", LVCFMT_LEFT, 75);
	m_list.InsertColumn(ColIp, L"IP Address (public / local)", LVCFMT_LEFT, 170);
	m_list.InsertColumn(ColTag, L"Tag", LVCFMT_LEFT, 110);
	m_list.InsertColumn(ColFirmware, L"Firmware", LVCFMT_LEFT, 70);
	m_list.InsertColumn(ColFwStatus, L"Firmware Status", LVCFMT_LEFT, 130);
	m_list.InsertColumn(ColPlugins, L"Plugins", LVCFMT_LEFT, 260);
	m_list.InsertColumn(ColLastSeen, L"Last Connection", LVCFMT_LEFT, 125);
	m_list.InsertColumn(ColVoltage, L"Voltage (V)", LVCFMT_RIGHT, 70);
	m_list.InsertColumn(ColCurrent, L"Current (A)", LVCFMT_RIGHT, 70);
	m_list.InsertColumn(ColParams, L"Parameters", LVCFMT_LEFT, 150);
	m_list.InsertColumn(ColAlarms, L"Alarms", LVCFMT_LEFT, 130);
	m_list.InsertColumn(ColPlatform, L"Platform", LVCFMT_LEFT, 65);
	m_list.InsertColumn(ColServer, L"Via Server", LVCFMT_LEFT, 100);
	m_progress.SetRange(0, 100);
	m_log.SetHorizontalExtent(2000);

	SetupAnchors();   // must run while the controls still have their designed positions

	// show the last saved snapshot immediately, before the server answers
	std::string err;
	if (m_db.Open(LocalDb::DefaultPath(), err)) {
		AddLog(L"Local database: " + CString(LocalDb::DefaultPath().c_str()));
		std::vector<DeviceInfo> cached;
		if (m_db.LoadDevices(cached, err) && !cached.empty()) {
			ApplyDevices(cached, false);
			AddLog(L"Loaded cached devices from local database.");
		}
	} else {
		AddLog(L"Cannot open local database: " + W(err));
	}
	LoadSettings();

	StartWorker();
	SetTimer(kRefreshTimer, kRefreshMs, nullptr);

	QueueConnect(false);   // server discovery and connection are automatic

	return TRUE;  // return TRUE  unless you set the focus to a control
}

// Overridden so that pressing Enter does nothing (the dialog closes only via Cancel/X).
void CIOTManagerDlg::OnOK()
{
	// Enter must not close the manager.
}

void CIOTManagerDlg::OnSysCommand(UINT nID, LPARAM lParam)
{
	if ((nID & 0xFFF0) == IDM_ABOUTBOX)
	{
		CAboutDlg dlgAbout;
		dlgAbout.DoModal();
	}
	else
	{
		CDialogEx::OnSysCommand(nID, lParam);
	}
}

// If you add a minimize button to your dialog, you will need the code below
//  to draw the icon.  For MFC applications using the document/view model,
//  this is automatically done for you by the framework.

void CIOTManagerDlg::OnPaint()
{
	if (IsIconic())
	{
		CPaintDC dc(this); // device context for painting

		SendMessage(WM_ICONERASEBKGND, reinterpret_cast<WPARAM>(dc.GetSafeHdc()), 0);

		// Center icon in client rectangle
		int cxIcon = GetSystemMetrics(SM_CXICON);
		int cyIcon = GetSystemMetrics(SM_CYICON);
		CRect rect;
		GetClientRect(&rect);
		int x = (rect.Width() - cxIcon + 1) / 2;
		int y = (rect.Height() - cyIcon + 1) / 2;

		// Draw the icon
		dc.DrawIcon(x, y, m_hIcon);
	}
	else
	{
		CDialogEx::OnPaint();
	}
}

// The system calls this function to obtain the cursor to display while the user drags
//  the minimized window.
HCURSOR CIOTManagerDlg::OnQueryDragIcon()
{
	return static_cast<HCURSOR>(m_hIcon);
}

// ------------------------------------------------------------------ worker thread

// Starts the single network worker thread (called once from OnInitDialog).
// The thread waits for jobs in m_jobs and runs them one at a time in FIFO order, so all
// ManagerClient calls are serialized. It exits when m_quit is set (StopWorker).
void CIOTManagerDlg::StartWorker()
{
	m_quit = false;
	m_worker = std::thread([this] {
		for (;;) {
			std::function<void()> job;
			{
				std::unique_lock<std::mutex> lock(m_mutex);
				m_cv.wait(lock, [this] { return m_quit || !m_jobs.empty(); });
				if (m_quit) return;
				job = std::move(m_jobs.front());
				m_jobs.pop_front();
			}
			// run outside the lock so the UI can keep queuing jobs while a request is in progress
			job();
		}
	});
}

// Stops the worker (UI thread, from OnDestroy): discards queued jobs, signals m_quit and
// waits for the thread to finish. Blocks until a job that is currently running returns.
void CIOTManagerDlg::StopWorker()
{
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_quit = true;
		m_jobs.clear();
	}
	m_cv.notify_all();
	if (m_worker.joinable()) m_worker.join();
}

// Queues a job for the worker thread and wakes it. Called on the UI thread.
// The job runs later on the worker: it may use m_client but must not touch MFC controls,
// m_db or m_devices; it reports results via PostLog / PostMessage.
void CIOTManagerDlg::PostJob(std::function<void()> job)
{
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_jobs.push_back(std::move(job));
	}
	m_cv.notify_one();
}

// Callable from any thread.
// Sends a log line to the UI thread via WM_APP_LOG (handled by OnLogMessage).
// status = true also shows the first line of the text in the connection status label.
// The heap-allocated CString is owned by the receiver; it is deleted here if posting fails.
void CIOTManagerDlg::PostLog(const CString& text, bool status)
{
	CString* p = new CString(text);
	if (!::PostMessage(m_hWnd, WM_APP_LOG, status ? 1 : 0, reinterpret_cast<LPARAM>(p))) delete p;
}

// Starts (or restarts) the connection to a broadcast server (UI thread).
// Reads servers/key/insecure from the controls, saves them, enables live refresh and queues a
// worker job that configures m_client and connects (discovering servers if needed), followed
// by a refresh. forceScan = true makes the client rescan for servers even if one is known.
void CIOTManagerDlg::QueueConnect(bool forceScan)
{
	CString serversText, key;
	GetDlgItemText(IDC_EDIT_SERVERS, serversText);
	GetDlgItemText(IDC_EDIT_KEY, key);
	std::vector<std::string> servers = SplitServers(serversText);   // optional preferred servers
	bool insecure = IsDlgButtonChecked(IDC_CHECK_INSECURE) == BST_CHECKED;
	SaveSettings();
	m_connectRequested = true;
	m_lastRefreshOk = true;
	SetDlgItemText(IDC_STATIC_STATUS, L"Searching for a broadcast server...");
	std::string k = U8(key);
	std::vector<std::string> known = m_knownServers;   // copy: the lambda must not read UI-thread members
	// worker thread from here on
	PostJob([this, servers, k, insecure, known, forceScan] {
		m_client.Configure(servers, k, insecure);
		if (m_client.KnownServers().empty()) m_client.SetKnownServers(known);   // seed with servers persisted from earlier runs
		// discovery progress goes to the log; the noisy "server not available" lines are suppressed
		m_client.SetDiscoveryLog([this](const std::string& s) {
			if (s.rfind("server not available", 0) != 0) PostLog(W(s));
		});
		if (forceScan) m_client.ForceScan();
		std::string err;
		if (m_client.EnsureConnected(err))
			PostLog(L"Connected to server '" + W(m_client.ServerName()) + L"' (" + W(m_client.ServerUrl()) + L")", true);
		else
			PostLog(L"Not connected: " + W(err), true);
	});
	QueueRefresh();
}

// Queues one device-list refresh (UI thread; called by the timer and after every command).
// Does nothing while live refresh is paused or if a refresh is already queued/running
// (m_refreshPending), so slow servers do not cause a backlog. The worker fetches the devices
// and posts a DevicesResult to the UI via WM_APP_DEVICES.
void CIOTManagerDlg::QueueRefresh()
{
	if (!m_connectRequested || m_refreshPending.exchange(true)) return;
	// worker thread: build the result and hand it over; OnDevicesResult takes ownership
	PostJob([this] {
		DevicesResult* r = new DevicesResult;
		r->ok = m_client.GetDevices(r->devices, r->error);
		r->serverUrl = m_client.ServerUrl();
		r->serverName = m_client.ServerName();
		r->knownServers = m_client.KnownServers();
		m_refreshPending = false;
		if (!::PostMessage(m_hWnd, WM_APP_DEVICES, 0, reinterpret_cast<LPARAM>(r))) delete r;
	});
}

// WM_APP_DEVICES handler (UI thread): takes ownership of the DevicesResult posted by the
// refresh job. Persists a changed known-server list, updates the status label and the device
// list on success, and logs errors only when they change (to avoid flooding the log while
// retrying). Results are ignored while live refresh is paused.
LRESULT CIOTManagerDlg::OnDevicesResult(WPARAM, LPARAM lParam)
{
	std::unique_ptr<DevicesResult> r(reinterpret_cast<DevicesResult*>(lParam));
	static std::string lastError;   // last logged refresh error; empty while connected
	if (!m_connectRequested) return 0;   // paused while showing local DB data
	if (r->knownServers != m_knownServers && !r->knownServers.empty()) {
		m_knownServers = r->knownServers;
		std::string joined;
		for (const auto& s : m_knownServers) joined += (joined.empty() ? "" : "\n") + s;
		m_db.SetSetting("known_servers", joined);
	}
	m_lastRefreshOk = r->ok;
	if (r->ok) m_currentServer = r->serverUrl;
	if (r->ok) {
		size_t online = 0;
		for (const auto& d : r->devices) online += d.online ? 1 : 0;
		CString status;
		status.Format(L"Connected to server '%s' (%s) - %u device(s), %u online", W(r->serverName).GetString(),
			W(r->serverUrl).GetString(), static_cast<unsigned>(r->devices.size()), static_cast<unsigned>(online));
		SetDlgItemText(IDC_STATIC_STATUS, status);
		ApplyDevices(r->devices, true);
		if (!lastError.empty()) AddLog(L"Connection restored: " + W(r->serverUrl));
		lastError.clear();
	} else {
		if (!r->serverUrl.empty())
			SetDlgItemText(IDC_STATIC_STATUS, L"Connected to '" + W(r->serverName) + L"' but request failed: " + W(r->error));
		else
			SetDlgItemText(IDC_STATIC_STATUS, L"Not connected - " + W(r->error) + L" (retrying automatically)");
		if (r->error != lastError) AddLog(L"Refresh failed: " + W(r->error));
		lastError = r->error;
	}
	return 0;
}

// WM_APP_LOG handler (UI thread): takes ownership of the posted CString and appends it to the
// log (multi-line text joined with " | "). wParam == 1 also puts its first line in the status label.
LRESULT CIOTManagerDlg::OnLogMessage(WPARAM wParam, LPARAM lParam)
{
	std::unique_ptr<CString> text(reinterpret_cast<CString*>(lParam));
	if (wParam == 1) {
		CString line = *text;
		int nl = line.Find(L'\n');
		SetDlgItemText(IDC_STATIC_STATUS, nl >= 0 ? line.Left(nl) : line);
	}
	CString copy = *text;
	copy.Replace(L"\n", L" | ");
	AddLog(copy);
	return 0;
}

// ------------------------------------------------------------------ list handling

// Writes all column texts of one list row from a DeviceInfo (UI thread).
// Only cells whose text actually changed are updated, which avoids flicker on every refresh.
void CIOTManagerDlg::FillRow(int row, const DeviceInfo& d)
{
	CString status = d.state == "uninstalled" ? L"Uninstalled" : (d.online ? L"Online" : L"Offline");
	if (!m_liveData) status += L" (cached)";

	CString ip = W(d.ip);
	if (!d.localIp.empty() && d.localIp != d.ip) ip += L" / " + W(d.localIp);

	// firmware status: add progress while an operation runs, or the error message if it failed
	CString fw = W(d.fwStatus);
	if (d.fwStatus == "downloading" || d.fwStatus == "verifying" || d.fwStatus == "installing" || d.fwStatus == "uninstalling")
		fw.AppendFormat(L" %d%%", d.fwProgress);
	else if (d.fwStatus == "failed" && !d.fwMessage.empty())
		fw += L": " + W(d.fwMessage);

	CString lastSeen = L"-";
	if (d.lastSeen > 0) lastSeen = CTime(static_cast<__time64_t>(d.lastSeen)).Format(L"%Y-%m-%d %H:%M:%S");

	CString v, a;
	v.Format(L"%.3f", d.voltage);
	a.Format(L"%.3f", d.current);

	// device parameters arrive as a JSON object; show them as "key=value, ..."
	CString params, alarms;
	mj::Value pv;
	if (mj::Value::parse(d.paramsJson, pv))
		for (const auto& kv : pv.members()) {
			if (!params.IsEmpty()) params += L", ";
			params += W(kv.first + "=" + kv.second.asString());
		}
	for (const auto& al : d.alarms) {
		if (!alarms.IsEmpty()) alarms += L", ";
		alarms += W(al);
	}
	if (params.IsEmpty()) params = L"-";
	if (alarms.IsEmpty()) alarms = d.online ? L"none" : L"-";

	const CString cols[] = { W(d.deviceId), status, ip, W(d.tag), W(d.firmware), fw, FormatPlugins(d.plugins), lastSeen, v, a,
		params, alarms, W(d.platform), W(d.lastServer) };
	for (int c = 0; c < _countof(cols); ++c) {
		if (m_list.GetItemText(row, c) != cols[c]) m_list.SetItemText(row, c, cols[c]);
	}
}

// Shows a new device list (UI thread). live = false marks the data as cached (local DB).
// If the rows are the same devices in the same order, cells are updated in place; otherwise
// the list is rebuilt while keeping the previous selection (by device id). Afterwards the
// progress bar and the plugin combo are updated for the selection.
void CIOTManagerDlg::ApplyDevices(const std::vector<DeviceInfo>& devices, bool live)
{
	m_liveData = live;
	bool sameRows = devices.size() == m_devices.size();
	for (size_t i = 0; sameRows && i < devices.size(); ++i) sameRows = devices[i].deviceId == m_devices[i].deviceId;

	if (sameRows) {
		m_devices = devices;
		for (size_t i = 0; i < m_devices.size(); ++i) FillRow(static_cast<int>(i), m_devices[i]);
	} else {
		std::vector<std::string> selected = SelectedIds();
		m_list.SetRedraw(FALSE);
		m_list.DeleteAllItems();
		m_devices = devices;
		for (size_t i = 0; i < m_devices.size(); ++i) {
			int row = m_list.InsertItem(static_cast<int>(i), W(m_devices[i].deviceId));
			FillRow(row, m_devices[i]);
			if (std::find(selected.begin(), selected.end(), m_devices[i].deviceId) != selected.end())
				m_list.SetItemState(row, LVIS_SELECTED, LVIS_SELECTED);
		}
		m_list.SetRedraw(TRUE);
		m_list.Invalidate();
	}
	UpdateProgressForSelection();
	UpdatePluginCombo();
}

// Lists the plugins present on the selected devices (for "Remove Plugin").
// Builds the sorted, distinct plugin names; if they equal the current combo items nothing is
// touched (so an open dropdown/selection is not disturbed), otherwise the combo is refilled
// and the previous selection kept when still present.
void CIOTManagerDlg::UpdatePluginCombo()
{
	std::vector<std::string> names;
	POSITION pos = m_list.GetFirstSelectedItemPosition();
	while (pos) {
		int idx = m_list.GetNextSelectedItem(pos);
		if (idx < 0 || idx >= static_cast<int>(m_devices.size())) continue;
		for (const auto& p : m_devices[idx].plugins)
			if (std::find(names.begin(), names.end(), p.name) == names.end()) names.push_back(p.name);
	}
	std::sort(names.begin(), names.end());
	CString current;
	if (m_pluginCombo.GetCurSel() >= 0) m_pluginCombo.GetLBText(m_pluginCombo.GetCurSel(), current);

	bool same = static_cast<int>(names.size()) == m_pluginCombo.GetCount();
	for (int i = 0; same && i < m_pluginCombo.GetCount(); ++i) {
		CString item;
		m_pluginCombo.GetLBText(i, item);
		same = item == W(names[static_cast<size_t>(i)]);
	}
	if (same) return;
	m_pluginCombo.ResetContent();
	for (const auto& n : names) m_pluginCombo.AddString(W(n));
	int sel = current.IsEmpty() ? CB_ERR : m_pluginCombo.FindStringExact(-1, current);
	m_pluginCombo.SetCurSel(sel != CB_ERR ? sel : (names.empty() ? -1 : 0));
}

// Returns the device ids of the selected list rows (rows map 1:1 to m_devices).
std::vector<std::string> CIOTManagerDlg::SelectedIds() const
{
	std::vector<std::string> ids;
	POSITION pos = m_list.GetFirstSelectedItemPosition();
	while (pos) {
		int idx = m_list.GetNextSelectedItem(pos);
		if (idx >= 0 && idx < static_cast<int>(m_devices.size())) ids.push_back(m_devices[idx].deviceId);
	}
	return ids;
}

// Updates the progress bar and progress label for the first selected device: shows an active
// plugin operation if one runs and no firmware operation is busy, otherwise the firmware status.
void CIOTManagerDlg::UpdateProgressForSelection()
{
	POSITION pos = m_list.GetFirstSelectedItemPosition();
	int idx = pos ? m_list.GetNextSelectedItem(pos) : -1;
	if (idx < 0 || idx >= static_cast<int>(m_devices.size())) {
		m_progress.SetPos(0);
		SetDlgItemText(IDC_STATIC_PROGRESS, L"Progress: select a device");
		return;
	}
	const DeviceInfo& d = m_devices[idx];
	CString text;
	// an active plugin operation takes precedence over the (idle) firmware status
	auto busy = std::find_if(d.plugins.begin(), d.plugins.end(), [](const PluginState& p) { return p.Busy(); });
	bool fwBusy = d.fwStatus == "downloading" || d.fwStatus == "verifying" || d.fwStatus == "installing" || d.fwStatus == "uninstalling";
	if (busy != d.plugins.end() && !fwBusy) {
		m_progress.SetPos(busy->progress);
		text.Format(L"%s plugin %s: %s %d%% %s", W(d.deviceId).GetString(), W(busy->name).GetString(),
			W(busy->status).GetString(), busy->progress, W(busy->message).GetString());
	} else {
		m_progress.SetPos(d.fwProgress);
		text.Format(L"%s firmware: %s %d%% %s", W(d.deviceId).GetString(), W(d.fwStatus).GetString(), d.fwProgress, W(d.fwMessage).GetString());
	}
	SetDlgItemText(IDC_STATIC_PROGRESS, text);
}

// LVN_ITEMCHANGED handler: when the selection changes, refreshes the progress display and the
// plugin combo, and copies the tag of a single selected device into the tag edit box.
void CIOTManagerDlg::OnListItemChanged(NMHDR* pNMHDR, LRESULT* pResult)
{
	LPNMLISTVIEW p = reinterpret_cast<LPNMLISTVIEW>(pNMHDR);
	if ((p->uChanged & LVIF_STATE) && ((p->uNewState ^ p->uOldState) & LVIS_SELECTED)) {
		UpdateProgressForSelection();
		UpdatePluginCombo();
		std::vector<std::string> ids = SelectedIds();
		if (ids.size() == 1) {
			for (const auto& d : m_devices)
				if (d.deviceId == ids[0]) SetDlgItemText(IDC_EDIT_TAG, W(d.tag));
		}
	}
	*pResult = 0;
}

// Appends a time-stamped line to the log list box (UI thread only; other threads use PostLog).
// Keeps at most 500 lines and scrolls to the newest one.
void CIOTManagerDlg::AddLog(const CString& text)
{
	CString line = CTime::GetCurrentTime().Format(L"[%H:%M:%S] ") + text;
	int idx = m_log.AddString(line);
	while (m_log.GetCount() > 500) { m_log.DeleteString(0); --idx; }
	m_log.SetTopIndex(idx);
}

// ------------------------------------------------------------------ settings

// Loads the settings from the local DB into the controls and m_knownServers:
// "servers" (preferred servers, newline separated), "known_servers" (discovered servers),
// "manager_key" (DPAPI-encrypted; a placeholder is shown if none is stored) and "insecure".
void CIOTManagerDlg::LoadSettings()
{
	std::string servers, key, insecure;
	if (m_db.GetSetting("servers", servers)) {
		CString s = W(servers);
		s.Replace(L"\n", L"\r\n");
		SetDlgItemText(IDC_EDIT_SERVERS, s);
	}
	std::string known;
	m_knownServers.clear();
	if (m_db.GetSetting("known_servers", known)) {
		// split the newline-separated list, skipping empty lines
		size_t pos = 0;
		while (pos <= known.size()) {
			size_t nl = known.find('\n', pos);
			std::string item = known.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
			if (!item.empty()) m_knownServers.push_back(item);
			if (nl == std::string::npos) break;
			pos = nl + 1;
		}
	}
	if (m_db.GetSetting("manager_key", key)) SetDlgItemText(IDC_EDIT_KEY, W(Unprotect(key)));
	else SetDlgItemText(IDC_EDIT_KEY, L"CHANGE_ME_MANAGER_KEY");
	if (m_db.GetSetting("insecure", insecure)) CheckDlgButton(IDC_CHECK_INSECURE, insecure == "1" ? BST_CHECKED : BST_UNCHECKED);
}

// Saves the server list, the manager key (encrypted with Protect) and the insecure flag from
// the controls to the local DB. Called whenever a connection is (re)started.
void CIOTManagerDlg::SaveSettings()
{
	CString serversText, key;
	GetDlgItemText(IDC_EDIT_SERVERS, serversText);
	GetDlgItemText(IDC_EDIT_KEY, key);
	std::string joined;
	for (const auto& s : SplitServers(serversText)) joined += (joined.empty() ? "" : "\n") + s;
	m_db.SetSetting("servers", joined);
	m_db.SetSetting("manager_key", Protect(U8(key)));
	m_db.SetSetting("insecure", IsDlgButtonChecked(IDC_CHECK_INSECURE) == BST_CHECKED ? "1" : "0");
}

// ------------------------------------------------------------------ commands

// The command handlers below run on the UI thread: they validate the selection, ask for
// confirmation, copy the needed data and queue a worker job that calls the server. Each one
// ends with QueueRefresh so the list shows the new state soon.

// "Connect": reconnects with the current settings and forces a new server scan.
void CIOTManagerDlg::OnBnClickedConnect()
{
	QueueConnect(true);
}

// "Refresh": refreshes the list now; if live refresh was paused (local DB view) it reconnects.
void CIOTManagerDlg::OnBnClickedRefresh()
{
	if (!m_connectRequested) QueueConnect(false);
	else QueueRefresh();
}

// "Set Tag": sets the tag from the tag edit box (trimmed; empty clears it) on every selected
// device. The worker sends one request per device and logs each result.
void CIOTManagerDlg::OnBnClickedSetTag()
{
	std::vector<std::string> ids = SelectedIds();
	if (ids.empty()) { AfxMessageBox(L"Select one or more devices first.", MB_ICONINFORMATION); return; }
	if (!m_connectRequested) { AfxMessageBox(L"Connect to a broadcast server first.", MB_ICONINFORMATION); return; }
	CString tag;
	GetDlgItemText(IDC_EDIT_TAG, tag);
	std::string t = U8(tag.Trim());
	PostJob([this, ids, t] {
		for (const auto& id : ids) {
			std::string err;
			if (m_client.SetTag(id, t, err)) PostLog(L"Tag of " + W(id) + L" set to '" + W(t) + L"'");
			else PostLog(L"Set tag failed for " + W(id) + L": " + W(err));
		}
	});
	QueueRefresh();
}

// "Upgrade": firmware upgrade of the selected devices.
// CUpgradeDlg groups the devices by platform and lets the user pick a firmware file and an
// upgrade method per group, plus a version and optional parameters. The files are read here on
// the UI thread; the worker then uploads each distinct file only once (several groups may use
// the same image) and queues one upgrade command per group.
void CIOTManagerDlg::OnBnClickedUpgrade()
{
	std::vector<std::string> ids = SelectedIds();
	if (ids.empty()) { AfxMessageBox(L"Select one or more devices to upgrade.", MB_ICONINFORMATION); return; }
	if (!m_connectRequested) { AfxMessageBox(L"Connect to a broadcast server first.", MB_ICONINFORMATION); return; }
	std::vector<DeviceInfo> selected;
	for (const auto& d : m_devices)
		if (std::find(ids.begin(), ids.end(), d.deviceId) != ids.end()) selected.push_back(d);

	CUpgradeDlg dlg(CUpgradeDlg::BuildGroups(selected), this);
	if (dlg.DoModal() != IDOK) return;

	// read every distinct firmware file once (several platforms may share one image)
	std::map<CString, std::string> files;   // file path -> file contents
	for (const auto& g : dlg.m_groups) {
		if (files.count(g.file)) continue;
		try {
			CFile file(g.file, CFile::modeRead | CFile::shareDenyWrite);
			ULONGLONG len = file.GetLength();
			if (len == 0 || len > kMaxFirmwareBytes) throw new CFileException(CFileException::genericException);
			std::string data(static_cast<size_t>(len), '\0');
			if (file.Read(&data[0], static_cast<UINT>(len)) != len) throw new CFileException(CFileException::endOfFile);
			files[g.file] = std::move(data);
		} catch (CException* e) {
			e->Delete();
			AfxMessageBox(L"Cannot read the firmware file " + g.file, MB_ICONERROR);
			return;
		}
	}

	// One upgrade request per platform group: target devices, platform, method id,
	// fileKey (UTF-8 path, key into the data map) and fileName (shown to the server/log).
	struct Job { std::vector<std::string> ids; std::string platform, method, fileKey, fileName; };
	std::vector<Job> jobs;
	for (const auto& g : dlg.m_groups) {
		CString name = g.file.Mid(g.file.ReverseFind(L'\\') + 1);
		jobs.push_back({ g.deviceIds, g.platform, g.methods[static_cast<size_t>(g.method)].id, U8(g.file), U8(name) });
		AddLog(L"Upgrade " + W(g.platform) + L": " + W(jobs.back().method) + L" with " + name);
	}
	// copies for the worker lambda (UTF-8 keys, no MFC objects)
	std::map<std::string, std::string> data;   // fileKey -> file contents
	for (const auto& f : files) data[U8(f.first)] = f.second;
	std::string ver = U8(dlg.m_version);
	mj::Value params = dlg.m_params;

	// worker thread: upload each file once, then queue the upgrade for each group
	PostJob([this, jobs, data, ver, params] {
		std::map<std::string, long long> uploaded;   // file -> firmware id
		for (const auto& j : jobs) {
			std::string err;
			long long fwId = 0;
			auto it = uploaded.find(j.fileKey);
			if (it != uploaded.end()) {
				fwId = it->second;
			} else {
				const std::string& bytes = data.at(j.fileKey);
				if (!m_client.UploadFirmware(j.fileName, ver, bytes, fwId, err)) {
					PostLog(L"Firmware upload failed (" + W(j.fileName) + L"): " + W(err));
					continue;   // skip this group; a later group with the same file will retry the upload
				}
				uploaded[j.fileKey] = fwId;
				CString line;
				line.Format(L"Firmware %s uploaded (id %lld, %u bytes)", W(j.fileName).GetString(), fwId, static_cast<unsigned>(bytes.size()));
				PostLog(line);
			}
			int queued = 0;   // number of devices the server actually queued the command for
			CString line;
			if (m_client.Upgrade(j.ids, fwId, j.method, params, queued, err)) {
				line.Format(L"Upgrade (%s, method %s) queued for %d of %u device(s).", W(j.platform).GetString(), W(j.method).GetString(),
					queued, static_cast<unsigned>(j.ids.size()));
				PostLog(line);
			} else {
				PostLog(L"Upgrade request failed (" + W(j.platform) + L"): " + W(err));
			}
		}
	});
	QueueRefresh();
}

// "Uninstall": after confirmation, asks the server to queue an uninstall command (removal of
// the client software) for the selected devices.
void CIOTManagerDlg::OnBnClickedUninstall()
{
	std::vector<std::string> ids = SelectedIds();
	if (ids.empty()) { AfxMessageBox(L"Select one or more devices to uninstall.", MB_ICONINFORMATION); return; }
	if (!m_connectRequested) { AfxMessageBox(L"Connect to a broadcast server first.", MB_ICONINFORMATION); return; }
	CString msg;
	msg.Format(L"Uninstall the client software from %u device(s)?", static_cast<unsigned>(ids.size()));
	if (AfxMessageBox(msg, MB_YESNO | MB_ICONWARNING) != IDYES) return;
	PostJob([this, ids] {
		std::string err;
		int queued = 0;
		CString line;
		if (m_client.Uninstall(ids, queued, err)) {
			line.Format(L"Uninstall queued for %d of %u device(s).", queued, static_cast<unsigned>(ids.size()));
			PostLog(line);
		} else {
			PostLog(L"Uninstall request failed: " + W(err));
		}
	});
	QueueRefresh();
}

// "Delete": after confirmation, removes the selected device records from the server database
// (one request per device). Running devices re-register on their next heartbeat.
void CIOTManagerDlg::OnBnClickedDelete()
{
	std::vector<std::string> ids = SelectedIds();
	if (ids.empty()) { AfxMessageBox(L"Select one or more devices to remove.", MB_ICONINFORMATION); return; }
	if (!m_connectRequested) { AfxMessageBox(L"Connect to a broadcast server first.", MB_ICONINFORMATION); return; }
	if (AfxMessageBox(L"Remove the selected device records from the server database?\n(A running device registers again on its next heartbeat.)",
		MB_YESNO | MB_ICONQUESTION) != IDYES) return;
	PostJob([this, ids] {
		for (const auto& id : ids) {
			std::string err;
			if (m_client.DeleteDevice(id, err)) PostLog(L"Removed " + W(id));
			else PostLog(L"Remove failed for " + W(id) + L": " + W(err));
		}
	});
	QueueRefresh();
}

// "Save Local": stores the currently shown devices in the local DB (UI thread, no network).
void CIOTManagerDlg::OnBnClickedSaveLocal()
{
	if (m_devices.empty()) { AfxMessageBox(L"There are no devices to save.", MB_ICONINFORMATION); return; }
	std::string err;
	if (m_db.SaveDevices(m_devices, err)) {
		CString line;
		line.Format(L"Saved %u device(s) to local database.", static_cast<unsigned>(m_devices.size()));
		AddLog(line);
	} else {
		AfxMessageBox(L"Saving to local database failed: " + W(err), MB_ICONERROR);
	}
}

// "Load Local": shows the devices saved in the local DB and pauses live refresh so the cached
// view is not overwritten. "Refresh" or "Connect" resumes live data.
void CIOTManagerDlg::OnBnClickedLoadLocal()
{
	std::vector<DeviceInfo> cached;
	std::string err;
	if (!m_db.LoadDevices(cached, err)) {
		AfxMessageBox(L"Loading from local database failed: " + W(err), MB_ICONERROR);
		return;
	}
	m_connectRequested = false;   // pause live refresh so the cached data stays visible
	ApplyDevices(cached, false);
	SetDlgItemText(IDC_STATIC_STATUS, L"Showing local database (live refresh paused - click Refresh to resume)");
	CString line;
	line.Format(L"Loaded %u device(s) from local database.", static_cast<unsigned>(cached.size()));
	AddLog(line);
}

// "Install Plugin": lets the user pick a plugin library, checks it locally (size, binary
// platform, required exports, valid name), warns about devices with a different platform,
// then the worker uploads it once and queues the install command for the selected devices.
void CIOTManagerDlg::OnBnClickedInstallPlugin()
{
	std::vector<std::string> ids = SelectedIds();
	if (ids.empty()) { AfxMessageBox(L"Select one or more devices to install the plugin on.", MB_ICONINFORMATION); return; }
	if (!m_connectRequested) { AfxMessageBox(L"Connect to a broadcast server first.", MB_ICONINFORMATION); return; }
	CString version;
	GetDlgItemText(IDC_EDIT_PLUGINVER, version);
	version.Trim();
	if (version.IsEmpty()) {
		AfxMessageBox(L"Enter the plugin version (e.g. 1.0.0) before choosing the plugin file.", MB_ICONINFORMATION);
		GetDlgItem(IDC_EDIT_PLUGINVER)->SetFocus();
		return;
	}
	CFileDialog dlg(TRUE, nullptr, nullptr, OFN_FILEMUSTEXIST | OFN_HIDEREADONLY,
		L"Plugins (*.dll;*.so;*.dylib)|*.dll;*.so;*.dylib|All files (*.*)|*.*||", this);
	if (dlg.DoModal() != IDOK) return;

	std::string data;
	try {
		CFile file(dlg.GetPathName(), CFile::modeRead | CFile::shareDenyWrite);
		ULONGLONG len = file.GetLength();
		if (len == 0 || len > kMaxFirmwareBytes) {
			AfxMessageBox(L"Plugin file must be between 1 byte and 32 MB.", MB_ICONWARNING);
			return;
		}
		data.resize(static_cast<size_t>(len));
		if (file.Read(&data[0], static_cast<UINT>(len)) != len) throw new CFileException(CFileException::endOfFile);
	} catch (CException* e) {
		e->Delete();
		AfxMessageBox(L"Cannot read the plugin file.", MB_ICONERROR);
		return;
	}

	// platform string of the binary (e.g. windows-x64, linux-arm64, macos-universal); empty = unknown format
	std::string platform = iot::DetectBinaryPlatform(data);
	if (platform.empty()) {
		AfxMessageBox(L"The file is not a recognized plugin library (Windows DLL, Linux .so or macOS .dylib).", MB_ICONWARNING);
		return;
	}
	// export names are stored as plain strings in PE, ELF and Mach-O symbol tables
	if (data.find("iot_plugin_info") == std::string::npos || data.find("iot_plugin_start") == std::string::npos) {
		AfxMessageBox(L"This library is not an IOT plugin: it does not export iot_plugin_info / iot_plugin_start.\n\n"
			L"Build plugins against Common\\IotPluginApi.h (see Plugins\\TempSensor).", MB_ICONWARNING);
		return;
	}
	CString title = dlg.GetFileTitle();          // file name without extension = plugin name
	if (title.Left(3) == L"lib" && dlg.GetFileExt().CompareNoCase(L"dll") != 0) title = title.Mid(3);
	std::string name = U8(title);
	if (!ValidPluginName(name)) {
		AfxMessageBox(L"The plugin file name must start with a letter or digit and contain only letters, digits, '_', '.' or '-'.", MB_ICONWARNING);
		return;
	}

	// count selected devices whose reported platform does not match the binary
	// (a macOS universal binary matches every macos-* device); they are warned about, not excluded
	unsigned mismatched = 0;
	for (const auto& id : ids)
		for (const auto& d : m_devices)
			if (d.deviceId == id && !d.platform.empty() && d.platform != platform &&
				!(platform == "macos-universal" && d.platform.rfind("macos-", 0) == 0)) ++mismatched;
	CString msg;
	msg.Format(L"Install plugin '%s' %s (%s) on %u device(s)?", title.GetString(), version.GetString(), W(platform).GetString(),
		static_cast<unsigned>(ids.size()));
	if (mismatched > 0)
		msg.AppendFormat(L"\n\nWarning: %u selected device(s) report a different platform and will reject this build.", mismatched);
	if (AfxMessageBox(msg, MB_YESNO | (mismatched ? MB_ICONWARNING : MB_ICONQUESTION)) != IDYES) return;

	std::string ver = U8(version);
	AddLog(L"Uploading plugin " + title + L" " + version + L" (" + W(platform) + L")...");
	// worker thread: upload, then queue installation using the returned plugin id
	PostJob([this, ids, name, ver, platform, data] {
		std::string err;
		long long pluginId = 0;
		if (!m_client.UploadPlugin(name, ver, platform, data, pluginId, err)) {
			PostLog(L"Plugin upload failed: " + W(err));
			return;
		}
		int queued = 0;
		CString line;
		if (m_client.InstallPlugin(ids, pluginId, queued, err)) {
			line.Format(L"Plugin %s queued for installation on %d of %u device(s).", W(name).GetString(), queued, static_cast<unsigned>(ids.size()));
			PostLog(line);
		} else {
			PostLog(L"Plugin install request failed: " + W(err));
		}
	});
	QueueRefresh();
}

// "Remove Plugin": after confirmation, queues removal of the plugin chosen in the combo on the
// selected devices; the log shows for how many devices the server queued it.
void CIOTManagerDlg::OnBnClickedRemovePlugin()
{
	std::vector<std::string> ids = SelectedIds();
	if (ids.empty()) { AfxMessageBox(L"Select one or more devices first.", MB_ICONINFORMATION); return; }
	if (!m_connectRequested) { AfxMessageBox(L"Connect to a broadcast server first.", MB_ICONINFORMATION); return; }
	int sel = m_pluginCombo.GetCurSel();
	if (sel < 0) { AfxMessageBox(L"The selected device(s) have no plugins.", MB_ICONINFORMATION); return; }
	CString plugin;
	m_pluginCombo.GetLBText(sel, plugin);
	CString msg;
	msg.Format(L"Remove plugin '%s' from %u device(s)?", plugin.GetString(), static_cast<unsigned>(ids.size()));
	if (AfxMessageBox(msg, MB_YESNO | MB_ICONQUESTION) != IDYES) return;
	std::string name = U8(plugin);
	PostJob([this, ids, name] {
		std::string err;
		int queued = 0;
		CString line;
		if (m_client.RemovePlugin(ids, name, queued, err)) {
			line.Format(L"Plugin %s removal queued for %d of %u device(s).", W(name).GetString(), queued, static_cast<unsigned>(ids.size()));
			PostLog(line);
		} else {
			PostLog(L"Plugin removal request failed: " + W(err));
		}
	});
	QueueRefresh();
}

// ------------------------------------------------------------------ window management

// Refresh timer (every kRefreshMs, UI thread): queues a refresh; QueueRefresh itself skips it
// if one is still pending or live refresh is paused.
void CIOTManagerDlg::OnTimer(UINT_PTR nIDEvent)
{
	// While no server is reachable, search every 10 s instead of every 2 s.
	if (nIDEvent == kRefreshTimer && (m_lastRefreshOk || ++m_failTicks % 5 == 0)) QueueRefresh();
	CDialogEx::OnTimer(nIDEvent);
}

// "Console": opens a modeless console window for exactly one selected device. The console uses
// its own connection, so it gets the server list (current server first, then the configured
// ones), the known servers, the key and the insecure flag. Its HWND is remembered in m_consoles
// (after dropping already closed windows) so OnDestroy can close it.
void CIOTManagerDlg::OnBnClickedConsole()
{
	std::vector<std::string> ids = SelectedIds();
	if (ids.size() != 1) { AfxMessageBox(L"Select exactly one device to open its console.", MB_ICONINFORMATION); return; }
	if (!m_connectRequested) { AfxMessageBox(L"Connect to a broadcast server first.", MB_ICONINFORMATION); return; }
	CString serversText, key;
	GetDlgItemText(IDC_EDIT_SERVERS, serversText);
	GetDlgItemText(IDC_EDIT_KEY, key);
	ConsoleConnection conn;
	if (!m_currentServer.empty()) conn.servers.push_back(m_currentServer);
	for (const auto& s : SplitServers(serversText))
		if (s != m_currentServer) conn.servers.push_back(s);
	conn.knownServers = m_knownServers;
	conn.key = U8(key);
	conn.insecure = IsDlgButtonChecked(IDC_CHECK_INSECURE) == BST_CHECKED;
	std::string tag;
	for (const auto& d : m_devices)
		if (d.deviceId == ids[0]) tag = d.tag;
	if (CConsoleDlg* dlg = CConsoleDlg::Open(this, ids[0], tag, conn)) {
		m_consoles.erase(std::remove_if(m_consoles.begin(), m_consoles.end(), [](HWND h) { return !::IsWindow(h); }), m_consoles.end());
		m_consoles.push_back(dlg->GetSafeHwnd());
		AddLog(L"Console opened for " + W(ids[0]));
	}
}

// Window teardown (UI thread): closes open consoles, stops the timer and the worker thread,
// then removes WM_APP_* messages still in the queue and frees their heap payloads (otherwise
// they would leak, since their handlers no longer run).
void CIOTManagerDlg::OnDestroy()
{
	for (HWND h : m_consoles)
		if (::IsWindow(h)) ::DestroyWindow(h);
	m_consoles.clear();
	KillTimer(kRefreshTimer);
	StopWorker();
	MSG msg;
	while (::PeekMessage(&msg, m_hWnd, WM_APP_DEVICES, WM_APP_LOG, PM_REMOVE)) {
		if (msg.message == WM_APP_DEVICES) delete reinterpret_cast<DevicesResult*>(msg.lParam);
		else delete reinterpret_cast<CString*>(msg.lParam);
	}
	CDialogEx::OnDestroy();
}

// Records the initial client size and each resizable control's rectangle (OnInitDialog).
// The table says per control whether it moves right/down with the dialog or stretches in
// width/height: the device list grows in both directions, the bottom controls move down,
// the progress bar and the log stretch horizontally, and Cancel sticks to the bottom-right.
void CIOTManagerDlg::SetupAnchors()
{
	struct Def { UINT id; bool moveX, moveY, sizeX, sizeY; };
	const Def defs[] = {
		{ IDC_STATIC_STATUS, false, false, true, false },
		{ IDC_LIST_DEVICES, false, false, true, true },
		{ IDC_STATIC_TAG, false, true, false, false },
		{ IDC_EDIT_TAG, false, true, false, false },
		{ IDC_BTN_SETTAG, false, true, false, false },
		{ IDC_BTN_UPGRADE, false, true, false, false },
		{ IDC_BTN_UNINSTALL, false, true, false, false },
		{ IDC_BTN_DELETE, false, true, false, false },
		{ IDC_STATIC_PLUGIN, false, true, false, false },
		{ IDC_COMBO_PLUGIN, false, true, false, false },
		{ IDC_BTN_REMOVE_PLUGIN, false, true, false, false },
		{ IDC_STATIC_PLUGINVER, false, true, false, false },
		{ IDC_EDIT_PLUGINVER, false, true, false, false },
		{ IDC_BTN_INSTALL_PLUGIN, false, true, false, false },
		{ IDC_STATIC_PROGRESS, false, true, false, false },
		{ IDC_PROGRESS_FW, false, true, true, false },
		{ IDC_LIST_LOG, false, true, true, false },
		{ IDC_BTN_REFRESH, false, true, false, false },
		{ IDC_BTN_SAVE_LOCAL, false, true, false, false },
		{ IDC_BTN_LOAD_LOCAL, false, true, false, false },
		{ IDC_BTN_CONSOLE, false, true, false, false },
		{ IDCANCEL, true, true, false, false },
	};
	CRect client;
	GetClientRect(&client);
	m_initialClient = client.Size();
	m_anchors.clear();
	for (const auto& d : defs) {
		CWnd* w = GetDlgItem(d.id);
		if (!w) continue;
		CRect r;
		w->GetWindowRect(&r);
		ScreenToClient(&r);
		m_anchors.push_back({ d.id, r, d.moveX, d.moveY, d.sizeX, d.sizeY });
	}
}

// Repositions the anchored controls by the difference between the current and the initial
// client size. Uses DeferWindowPos to move all controls in one step (less flicker).
void CIOTManagerDlg::OnSize(UINT nType, int cx, int cy)
{
	CDialogEx::OnSize(nType, cx, cy);
	if (m_anchors.empty() || nType == SIZE_MINIMIZED) return;
	int dx = cx - m_initialClient.cx, dy = cy - m_initialClient.cy;
	HDWP hdwp = ::BeginDeferWindowPos(static_cast<int>(m_anchors.size()));
	for (const auto& a : m_anchors) {
		CRect r = a.rect;
		if (a.moveX) r.OffsetRect(dx, 0);
		if (a.moveY) r.OffsetRect(0, dy);
		if (a.sizeX) r.right += dx;
		if (a.sizeY) r.bottom += dy;
		if (hdwp) hdwp = ::DeferWindowPos(hdwp, GetDlgItem(a.id)->GetSafeHwnd(), nullptr, r.left, r.top, r.Width(), r.Height(), SWP_NOZORDER | SWP_NOACTIVATE);
	}
	if (hdwp) ::EndDeferWindowPos(hdwp);
	Invalidate();
}

// Prevents the window from being made smaller than its designed (initial) size.
void CIOTManagerDlg::OnGetMinMaxInfo(MINMAXINFO* lpMMI)
{
	if (m_initialClient.cx > 0) {
		CRect r(0, 0, m_initialClient.cx, m_initialClient.cy);
		::AdjustWindowRectEx(&r, GetStyle(), FALSE, GetExStyle());
		lpMMI->ptMinTrackSize.x = r.Width();
		lpMMI->ptMinTrackSize.y = r.Height();
	}
	CDialogEx::OnGetMinMaxInfo(lpMMI);
}

