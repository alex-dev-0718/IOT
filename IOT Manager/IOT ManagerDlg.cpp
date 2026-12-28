
// IOT ManagerDlg.cpp : implementation file
//

#include "pch.h"
#include "framework.h"
#include "IOT Manager.h"
#include "IOT ManagerDlg.h"
#include "afxdialogex.h"
#include "ConsoleDlg.h"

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

namespace {

const UINT_PTR kRefreshTimer = 1;
const UINT kRefreshMs = 2000;
const ULONGLONG kMaxFirmwareBytes = 32ull * 1024 * 1024;

enum Column { ColId, ColStatus, ColIp, ColTag, ColFirmware, ColFwStatus, ColPlugins, ColLastSeen, ColVoltage, ColCurrent, ColParams, ColAlarms, ColPlatform, ColServer };

CString W(const std::string& s)
{
	return CString(CA2W(s.c_str(), CP_UTF8));
}

std::string U8(const CString& s)
{
	return std::string(CW2A(s, CP_UTF8));
}

// Per-user DPAPI encryption so the manager key is not stored in clear text in the local DB.
std::string Protect(const std::string& plain)
{
	DATA_BLOB in{ static_cast<DWORD>(plain.size()), reinterpret_cast<BYTE*>(const_cast<char*>(plain.data())) }, out{};
	if (!CryptProtectData(&in, L"IOTManager", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return std::string();
	DWORD len = 0;
	CryptBinaryToStringA(out.pbData, out.cbData, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &len);
	std::string b64(len, '\0');
	CryptBinaryToStringA(out.pbData, out.cbData, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, &b64[0], &len);
	b64.resize(len);
	LocalFree(out.pbData);
	return b64;
}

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

// "temp_sensor 1.0.0 running [temperature_c=22.9 humidity_pct=44.1]; gps 0.3 downloading 40%"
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

// Target platform of a plugin binary from its header: PE (Windows), ELF (Linux), Mach-O (macOS).
std::string DetectPluginPlatform(const std::string& d)
{
	auto u16 = [&](size_t o) { return o + 2 <= d.size() ? static_cast<unsigned>(static_cast<unsigned char>(d[o]) | (static_cast<unsigned char>(d[o + 1]) << 8)) : 0u; };
	auto u32 = [&](size_t o) { return o + 4 <= d.size() ? (u16(o) | (u16(o + 2) << 16)) : 0u; };
	if (d.size() > 0x40 && d[0] == 'M' && d[1] == 'Z') {
		size_t pe = u32(0x3C);
		if (pe + 6 <= d.size() && d.compare(pe, 4, std::string("PE\0\0", 4)) == 0) {
			switch (u16(pe + 4)) {
			case 0x8664: return "windows-x64";
			case 0x014C: return "windows-x86";
			case 0xAA64: return "windows-arm64";
			case 0x01C4: return "windows-arm";
			}
		}
		return std::string();
	}
	if (d.size() > 0x14 && d.compare(0, 4, "\x7F" "ELF") == 0) {
		switch (u16(0x12)) {
		case 0x3E: return "linux-x64";
		case 0x03: return "linux-x86";
		case 0xB7: return "linux-arm64";
		case 0x28: return "linux-arm";
		}
		return std::string();
	}
	if (d.size() > 8) {
		unsigned magic = u32(0);
		if (magic == 0xBEBAFECAu) return "macos-universal";   // CA FE BA BE (fat binary)
		if (magic == 0xFEEDFACFu) {
			switch (u32(4)) {
			case 0x01000007u: return "macos-x64";
			case 0x0100000Cu: return "macos-arm64";
			}
		}
	}
	return std::string();
}

bool ValidPluginName(const std::string& n)
{
	if (n.empty() || n.size() > 64 || !isalnum(static_cast<unsigned char>(n[0]))) return false;
	for (unsigned char c : n)
		if (!isalnum(c) && c != '_' && c != '.' && c != '-') return false;
	return true;
}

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

void CIOTManagerDlg::DoDataExchange(CDataExchange* pDX)
{
	CDialogEx::DoDataExchange(pDX);
	DDX_Control(pDX, IDC_LIST_DEVICES, m_list);
	DDX_Control(pDX, IDC_LIST_LOG, m_log);
	DDX_Control(pDX, IDC_PROGRESS_FW, m_progress);
	DDX_Control(pDX, IDC_COMBO_PLUGIN, m_pluginCombo);
}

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

	SetupAnchors();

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
			job();
		}
	});
}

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

void CIOTManagerDlg::PostJob(std::function<void()> job)
{
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_jobs.push_back(std::move(job));
	}
	m_cv.notify_one();
}

// Callable from any thread.
void CIOTManagerDlg::PostLog(const CString& text, bool status)
{
	CString* p = new CString(text);
	if (!::PostMessage(m_hWnd, WM_APP_LOG, status ? 1 : 0, reinterpret_cast<LPARAM>(p))) delete p;
}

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
	std::vector<std::string> known = m_knownServers;
	PostJob([this, servers, k, insecure, known, forceScan] {
		m_client.Configure(servers, k, insecure);
		if (m_client.KnownServers().empty()) m_client.SetKnownServers(known);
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

void CIOTManagerDlg::QueueRefresh()
{
	if (!m_connectRequested || m_refreshPending.exchange(true)) return;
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

LRESULT CIOTManagerDlg::OnDevicesResult(WPARAM, LPARAM lParam)
{
	std::unique_ptr<DevicesResult> r(reinterpret_cast<DevicesResult*>(lParam));
	static std::string lastError;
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

void CIOTManagerDlg::FillRow(int row, const DeviceInfo& d)
{
	CString status = d.state == "uninstalled" ? L"Uninstalled" : (d.online ? L"Online" : L"Offline");
	if (!m_liveData) status += L" (cached)";

	CString ip = W(d.ip);
	if (!d.localIp.empty() && d.localIp != d.ip) ip += L" / " + W(d.localIp);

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

void CIOTManagerDlg::AddLog(const CString& text)
{
	CString line = CTime::GetCurrentTime().Format(L"[%H:%M:%S] ") + text;
	int idx = m_log.AddString(line);
	while (m_log.GetCount() > 500) { m_log.DeleteString(0); --idx; }
	m_log.SetTopIndex(idx);
}

// ------------------------------------------------------------------ settings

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

void CIOTManagerDlg::OnBnClickedConnect()
{
	QueueConnect(true);
}

void CIOTManagerDlg::OnBnClickedRefresh()
{
	if (!m_connectRequested) QueueConnect(false);
	else QueueRefresh();
}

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

void CIOTManagerDlg::OnBnClickedUpgrade()
{
	std::vector<std::string> ids = SelectedIds();
	if (ids.empty()) { AfxMessageBox(L"Select one or more devices to upgrade.", MB_ICONINFORMATION); return; }
	if (!m_connectRequested) { AfxMessageBox(L"Connect to a broadcast server first.", MB_ICONINFORMATION); return; }
	CString version;
	GetDlgItemText(IDC_EDIT_FWVER, version);
	version.Trim();
	if (version.IsEmpty()) {
		AfxMessageBox(L"Enter the firmware version (e.g. 1.1.0) before choosing the firmware file.", MB_ICONINFORMATION);
		GetDlgItem(IDC_EDIT_FWVER)->SetFocus();
		return;
	}

	// optional firmware parameters (empty field = keep the device's current value)
	mj::Value params = mj::Value::MakeObject();
	CString paramText;
	const struct { UINT id; const char* key; const wchar_t* label; } fields[] = {
		{ IDC_EDIT_LOWV, "low_voltage_limit", L"Low voltage limit" },
		{ IDC_EDIT_LOWA, "low_current_limit", L"Low current limit" },
	};
	for (const auto& f : fields) {
		CString text;
		GetDlgItemText(f.id, text);
		text.Trim();
		if (text.IsEmpty()) continue;
		wchar_t* end = nullptr;
		double value = wcstod(text, &end);
		if (!end || *end != L'\0' || !std::isfinite(value) || value < 0) {
			AfxMessageBox(CString(f.label) + L" must be a number >= 0 (or empty to keep the current value).", MB_ICONWARNING);
			GetDlgItem(f.id)->SetFocus();
			return;
		}
		params[f.key] = value;
		paramText.AppendFormat(L"\n  %s = %s", W(f.key).GetString(), text.GetString());
	}
	CFileDialog dlg(TRUE, nullptr, nullptr, OFN_FILEMUSTEXIST | OFN_HIDEREADONLY,
		L"Firmware images (*.bin;*.hex;*.img;*.fw)|*.bin;*.hex;*.img;*.fw|All files (*.*)|*.*||", this);
	if (dlg.DoModal() != IDOK) return;

	std::string data;
	try {
		CFile file(dlg.GetPathName(), CFile::modeRead | CFile::shareDenyWrite);
		ULONGLONG len = file.GetLength();
		if (len == 0 || len > kMaxFirmwareBytes) {
			AfxMessageBox(L"Firmware file must be between 1 byte and 32 MB.", MB_ICONWARNING);
			return;
		}
		data.resize(static_cast<size_t>(len));
		if (file.Read(&data[0], static_cast<UINT>(len)) != len) throw new CFileException(CFileException::endOfFile);
	} catch (CException* e) {
		e->Delete();
		AfxMessageBox(L"Cannot read the firmware file.", MB_ICONERROR);
		return;
	}

	CString msg;
	msg.Format(L"Upgrade %u device(s) to firmware %s using\n%s ?", static_cast<unsigned>(ids.size()), version.GetString(), dlg.GetPathName().GetString());
	msg += paramText.IsEmpty() ? CString(L"\n\nFirmware parameters: unchanged") : L"\n\nFirmware parameters:" + paramText;
	if (AfxMessageBox(msg, MB_YESNO | MB_ICONQUESTION) != IDYES) return;

	std::string name = U8(dlg.GetFileName()), ver = U8(version);
	AddLog(L"Uploading firmware " + version + L" (" + dlg.GetFileName() + L")...");
	PostJob([this, ids, name, ver, data, params] {
		std::string err;
		long long fwId = 0;
		if (!m_client.UploadFirmware(name, ver, data, fwId, err)) {
			PostLog(L"Firmware upload failed: " + W(err));
			return;
		}
		CString line;
		line.Format(L"Firmware uploaded (id %lld, %u bytes)", fwId, static_cast<unsigned>(data.size()));
		PostLog(line);
		int queued = 0;
		if (m_client.Upgrade(ids, fwId, params, queued, err)) {
			line.Format(L"Upgrade queued for %d of %u device(s); progress is shown in the list.", queued, static_cast<unsigned>(ids.size()));
			PostLog(line);
		} else {
			PostLog(L"Upgrade request failed: " + W(err));
		}
	});
	QueueRefresh();
}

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

	std::string platform = DetectPluginPlatform(data);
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

void CIOTManagerDlg::OnTimer(UINT_PTR nIDEvent)
{
	// While no server is reachable, search every 10 s instead of every 2 s.
	if (nIDEvent == kRefreshTimer && (m_lastRefreshOk || ++m_failTicks % 5 == 0)) QueueRefresh();
	CDialogEx::OnTimer(nIDEvent);
}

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

void CIOTManagerDlg::SetupAnchors()
{
	struct Def { UINT id; bool moveX, moveY, sizeX, sizeY; };
	const Def defs[] = {
		{ IDC_STATIC_STATUS, false, false, true, false },
		{ IDC_LIST_DEVICES, false, false, true, true },
		{ IDC_STATIC_TAG, false, true, false, false },
		{ IDC_EDIT_TAG, false, true, false, false },
		{ IDC_BTN_SETTAG, false, true, false, false },
		{ IDC_STATIC_FWVER, false, true, false, false },
		{ IDC_EDIT_FWVER, false, true, false, false },
		{ IDC_BTN_UPGRADE, false, true, false, false },
		{ IDC_BTN_UNINSTALL, false, true, false, false },
		{ IDC_BTN_DELETE, false, true, false, false },
		{ IDC_STATIC_PARAMS, false, true, false, false },
		{ IDC_STATIC_LOWV, false, true, false, false },
		{ IDC_EDIT_LOWV, false, true, false, false },
		{ IDC_STATIC_LOWA, false, true, false, false },
		{ IDC_EDIT_LOWA, false, true, false, false },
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

