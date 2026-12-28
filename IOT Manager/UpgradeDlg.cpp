// UpgradeDlg.cpp : see UpgradeDlg.h
#include "pch.h"
#include "framework.h"
#include "resource.h"
#include "afxdialogex.h"
#include "UpgradeDlg.h"

#include <algorithm>
#include <cmath>
#include <map>

#include "../Common/IotBinary.h"

#ifdef _DEBUG
#define new DEBUG_NEW
#endif

namespace {

// Converts a UTF-8 std::string (device/server data) to a UTF-16 CString for the UI.
CString W(const std::string& s)
{
	return CString(CA2W(s.c_str(), CP_UTF8));
}

// Largest accepted firmware file (32 MB); larger files are rejected before upload.
const ULONGLONG kMaxFirmwareBytes = 32ull * 1024 * 1024;

// Reads the first bytes of a file (enough for PE/ELF/Mach-O headers).
// path: file to read; head: receives up to the first 64 KB; size: receives the full file size in bytes.
// Returns false if the file cannot be opened or read (MFC exceptions are caught and swallowed).
bool ReadHeader(const CString& path, std::string& head, ULONGLONG& size)
{
	try {
		CFile f(path, CFile::modeRead | CFile::shareDenyWrite);
		size = f.GetLength();
		head.resize(static_cast<size_t>((std::min)(size, static_cast<ULONGLONG>(64 * 1024))));
		if (!head.empty()) head.resize(f.Read(&head[0], static_cast<UINT>(head.size())));   // shrink to the bytes actually read
		return true;
	} catch (CException* e) {
		e->Delete();
		return false;
	}
}

} // namespace

// Routes list selection, method combo changes and the Browse button to handlers.
BEGIN_MESSAGE_MAP(CUpgradeDlg, CDialogEx)
	ON_NOTIFY(LVN_ITEMCHANGED, IDC_UPG_LIST, &CUpgradeDlg::OnGroupChanged)
	ON_CBN_SELCHANGE(IDC_UPG_METHOD, &CUpgradeDlg::OnMethodChanged)
	ON_BN_CLICKED(IDC_UPG_BROWSE, &CUpgradeDlg::OnBrowse)
END_MESSAGE_MAP()

// Takes ownership of the groups to edit.
CUpgradeDlg::CUpgradeDlg(std::vector<UpgradeGroup> groups, CWnd* parent)
	: CDialogEx(IDD_UPGRADE, parent), m_groups(std::move(groups))
{
}

// Groups devices by platform and intersects their upgrade methods.
std::vector<UpgradeGroup> CUpgradeDlg::BuildGroups(const std::vector<DeviceInfo>& devices)
{
	std::vector<UpgradeGroup> groups;   // result, one entry per distinct platform
	for (const auto& d : devices) {
		std::string platform = d.platform.empty() ? "unknown" : d.platform;   // group key
		// devices that never reported methods (older clients) support the plain flash method
		std::vector<UpgradeMethod> methods = d.upgradeMethods;
		if (methods.empty()) methods.push_back({ "flash", "Flash image (single bank, overwrite)", false });

		// Find this platform's group; the first device of a platform creates it with all its methods.
		auto it = std::find_if(groups.begin(), groups.end(), [&](const UpgradeGroup& g) { return g.platform == platform; });
		if (it == groups.end()) {
			UpgradeGroup g;
			g.platform = platform;
			g.methods = methods;
			groups.push_back(g);
			it = groups.end() - 1;
		} else {
			// Method intersection: keep only the group's methods (in their existing order) that this
			// device also reports, compared by id, so whatever is chosen works on every device.
			std::vector<UpgradeMethod> common;   // methods supported by the group so far AND by this device
			for (const auto& m : it->methods)
				if (std::any_of(methods.begin(), methods.end(), [&](const UpgradeMethod& x) { return x.id == m.id; }))
					common.push_back(m);
			it->methods = common;
		}
		it->deviceIds.push_back(d.deviceId);
	}
	// Devices of one platform with nothing in common (e.g. mixed client versions): fall back to
	// flash so every group has at least one method (the dialog indexes methods[method]).
	for (auto& g : groups)
		if (g.methods.empty()) g.methods.push_back({ "flash", "Flash image (single bank, overwrite)", false });
	return groups;
}

// Sets up the group list and selects the first group (UI thread).
BOOL CUpgradeDlg::OnInitDialog()
{
	CDialogEx::OnInitDialog();
	m_list.SubclassDlgItem(IDC_UPG_LIST, this);
	m_method.SubclassDlgItem(IDC_UPG_METHOD, this);
	m_list.SetExtendedStyle(LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);
	m_list.InsertColumn(0, L"Platform", LVCFMT_LEFT, 95);
	m_list.InsertColumn(1, L"Devices", LVCFMT_RIGHT, 50);
	m_list.InsertColumn(2, L"Upgrade method", LVCFMT_LEFT, 170);
	m_list.InsertColumn(3, L"Firmware file", LVCFMT_LEFT, 260);

	size_t devices = 0;   // total number of devices over all groups, for the title
	for (size_t i = 0; i < m_groups.size(); ++i) {
		m_list.InsertItem(static_cast<int>(i), W(m_groups[i].platform));
		UpdateRow(static_cast<int>(i));
		devices += m_groups[i].deviceIds.size();
	}
	CString title;
	title.Format(L"Upgrade Firmware - %u device(s), %u platform(s)", static_cast<unsigned>(devices), static_cast<unsigned>(m_groups.size()));
	SetWindowText(title);
	// Selecting row 0 triggers OnGroupChanged; ShowGroup(0) is called explicitly as well so the
	// controls are filled (or disabled when there are no groups) in any case.
	if (!m_groups.empty()) m_list.SetItemState(0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
	ShowGroup(0);
	GetDlgItem(IDC_UPG_VERSION)->SetFocus();
	return FALSE;
}

// Index of the selected group row, or -1.
int CUpgradeDlg::CurrentGroup() const
{
	POSITION pos = m_list.GetFirstSelectedItemPosition();
	return pos ? m_list.GetNextSelectedItem(pos) : -1;
}

// Refreshes the text columns of row i (column 0, the platform, never changes).
void CUpgradeDlg::UpdateRow(int i)
{
	const UpgradeGroup& g = m_groups[static_cast<size_t>(i)];
	CString count;   // device count as text
	count.Format(L"%u", static_cast<unsigned>(g.deviceIds.size()));
	m_list.SetItemText(i, 1, count);
	m_list.SetItemText(i, 2, W(g.methods[static_cast<size_t>(g.method)].id));
	m_list.SetItemText(i, 3, g.file.IsEmpty() ? CString(L"(choose a file)") : g.file);
}

// Loads group index into the method combo, file box and hint (UI thread).
void CUpgradeDlg::ShowGroup(int index)
{
	m_updating = true;   // filling the combo must not be mistaken for a user change
	m_method.ResetContent();
	BOOL enable = index >= 0 && index < static_cast<int>(m_groups.size());   // valid group selected
	m_method.EnableWindow(enable);
	GetDlgItem(IDC_UPG_BROWSE)->EnableWindow(enable);
	if (!enable) {
		SetDlgItemText(IDC_UPG_FILE, L"");
		SetDlgItemText(IDC_UPG_HINT, L"Select a platform above.");
		m_updating = false;
		return;
	}
	const UpgradeGroup& g = m_groups[static_cast<size_t>(index)];
	for (const auto& m : g.methods) m_method.AddString(W(m.id + " - " + m.name));
	m_method.SetCurSel(g.method);
	SetDlgItemText(IDC_UPG_FILE, g.file);
	const UpgradeMethod& m = g.methods[static_cast<size_t>(g.method)];   // currently chosen method
	// explain what kind of file the chosen method expects
	CString hint = m.executable
		? L"This method replaces the client program: choose an iot_client executable built for " + W(g.platform) +
		  L". The device keeps its embedded data and restarts into the new program."
		: CString(L"This method writes the file as a firmware image into the device's embedded flash (any file type).");
	SetDlgItemText(IDC_UPG_HINT, hint);
	m_updating = false;
}

// Shows a group when its row becomes selected.
void CUpgradeDlg::OnGroupChanged(NMHDR* pNMHDR, LRESULT* pResult)
{
	LPNMLISTVIEW p = reinterpret_cast<LPNMLISTVIEW>(pNMHDR);
	// react only to the "became selected" transition, not to deselection or focus changes
	if ((p->uChanged & LVIF_STATE) && (p->uNewState & LVIS_SELECTED) && !(p->uOldState & LVIS_SELECTED)) ShowGroup(p->iItem);
	*pResult = 0;
}

// Stores the newly chosen method for the current group.
void CUpgradeDlg::OnMethodChanged()
{
	int i = CurrentGroup();
	if (m_updating || i < 0) return;
	UpgradeGroup& g = m_groups[static_cast<size_t>(i)];
	int sel = m_method.GetCurSel();   // combo items are in the same order as g.methods
	if (sel < 0) return;
	bool wasExecutable = g.methods[static_cast<size_t>(g.method)].executable;
	g.method = sel;
	// Executable methods need a client program for this platform, image methods accept any file.
	// A file chosen for one kind is not valid for the other, so force the user to pick again.
	if (wasExecutable != g.methods[static_cast<size_t>(sel)].executable) g.file.Empty();   // file type changes
	UpdateRow(i);
	ShowGroup(i);
}

// Validates size and, for executable methods, the binary's platform.
bool CUpgradeDlg::CheckFile(const UpgradeGroup& g, const CString& path, CString& problem) const
{
	std::string head;      // first bytes of the file, for executable format detection
	ULONGLONG size = 0;    // file size in bytes
	if (!ReadHeader(path, head, size)) { problem = L"Cannot read " + path; return false; }
	if (size == 0 || size > kMaxFirmwareBytes) { problem = L"The firmware file must be between 1 byte and 32 MB."; return false; }
	if (g.methods[static_cast<size_t>(g.method)].executable) {
		// platform the executable was built for (PE/ELF/Mach-O header), empty if not an executable
		std::string platform = iot::DetectBinaryPlatform(head);
		if (platform.empty()) { problem = L"The file is not an executable (expected an iot_client program for " + W(g.platform) + L")."; return false; }
		// devices that did not report a platform cannot be checked, so any executable is accepted
		if (g.platform != "unknown" && !iot::BinaryPlatformMatches(platform, g.platform)) {
			problem = L"The executable is built for " + W(platform) + L", but these devices are " + W(g.platform) + L".";
			return false;
		}
	}
	return true;
}

// Lets the user pick a firmware file for the current group (UI thread).
void CUpgradeDlg::OnBrowse()
{
	int i = CurrentGroup();
	if (i < 0) return;
	UpgradeGroup& g = m_groups[static_cast<size_t>(i)];
	bool executable = g.methods[static_cast<size_t>(g.method)].executable;   // current method needs a program
	// File-type filter: .exe for Windows executables, any file for other platforms' executables
	// (they have no extension), common image extensions for flash images.
	CString filter = executable
		? (g.platform.rfind("windows", 0) == 0 ? CString(L"Client executable (*.exe)|*.exe|All files (*.*)|*.*||")
											   : CString(L"Client executable (iot_client)|*|All files (*.*)|*.*||"))
		: CString(L"Firmware images (*.bin;*.hex;*.img;*.fw)|*.bin;*.hex;*.img;*.fw|All files (*.*)|*.*||");
	CFileDialog dlg(TRUE, nullptr, nullptr, OFN_FILEMUSTEXIST | OFN_HIDEREADONLY, filter, this);
	if (dlg.DoModal() != IDOK) return;
	CString problem;   // reason the file was rejected
	// an invalid file is rejected and the group keeps its previous file
	if (!CheckFile(g, dlg.GetPathName(), problem)) {
		AfxMessageBox(problem, MB_ICONWARNING);
		return;
	}
	g.file = dlg.GetPathName();
	// offer the same image to other platforms that use a non-executable method and have no file yet
	if (!executable)
		for (auto& other : m_groups)
			if (&other != &g && other.file.IsEmpty() && !other.methods[static_cast<size_t>(other.method)].executable) other.file = g.file;
	// other rows may have received the file too, so refresh all of them
	for (int r = 0; r < static_cast<int>(m_groups.size()); ++r) UpdateRow(r);
	ShowGroup(i);
}

// Validates all input and fills the result members before closing with IDOK.
void CUpgradeDlg::OnOK()
{
	// Step 1: firmware version is required.
	GetDlgItemText(IDC_UPG_VERSION, m_version);
	m_version.Trim();
	if (m_version.IsEmpty()) {
		AfxMessageBox(L"Enter the firmware version (e.g. 2.1.0).", MB_ICONINFORMATION);
		GetDlgItem(IDC_UPG_VERSION)->SetFocus();
		return;
	}
	// Step 2: every group needs a file, re-checked here because it may have changed on disk
	// since it was chosen; the first failing group is selected so the user can fix it.
	for (size_t i = 0; i < m_groups.size(); ++i) {
		CString problem;   // stays empty if this group is fine
		if (m_groups[i].file.IsEmpty()) problem = L"Choose a firmware file for the " + W(m_groups[i].platform) + L" devices.";
		else CheckFile(m_groups[i], m_groups[i].file, problem);
		if (!problem.IsEmpty()) {
			AfxMessageBox(problem, MB_ICONWARNING);
			m_list.SetItemState(static_cast<int>(i), LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
			return;
		}
	}

	// optional firmware parameters (empty field = keep the device's current value)
	m_params = mj::Value::MakeObject();
	// Step 3: parameter edit boxes and the JSON key/label each one maps to.
	const struct { UINT id; const char* key; const wchar_t* label; } fields[] = {
		{ IDC_EDIT_LOWV, "low_voltage_limit", L"Low voltage limit" },
		{ IDC_EDIT_LOWA, "low_current_limit", L"Low current limit" },
	};
	for (const auto& f : fields) {
		CString text;
		GetDlgItemText(f.id, text);
		text.Trim();
		if (text.IsEmpty()) continue;
		wchar_t* end = nullptr;   // first character wcstod could not parse
		double value = wcstod(text, &end);
		// reject trailing garbage, NaN/infinity and negative values
		if (!end || *end != L'\0' || !std::isfinite(value) || value < 0) {
			AfxMessageBox(CString(f.label) + L" must be a number >= 0 (or empty to keep the current value).", MB_ICONWARNING);
			GetDlgItem(f.id)->SetFocus();
			return;
		}
		m_params[f.key] = value;
	}
	CDialogEx::OnOK();
}
