// UpgradeDlg.h : "Upgrade Firmware" dialog - firmware file, upgrade method and parameters.
// Selected devices are grouped by platform because the available upgrade methods (and, for
// executable firmware, the firmware file itself) depend on the device platform.
#pragma once

#include <string>
#include <vector>

#include "ManagerClient.h"

// Selected devices that share one platform and therefore get the same method and firmware file.
// Created by CUpgradeDlg::BuildGroups, edited by the dialog (UI thread), read by the caller after IDOK.
struct UpgradeGroup {
	std::string platform;                 // e.g. windows-x64, linux-x64
	std::vector<std::string> deviceIds;   // devices in this group (ids from DeviceInfo::deviceId)
	std::vector<UpgradeMethod> methods;   // methods supported by every device in the group
	int method = 0;                       // index into methods
	CString file;                         // chosen firmware file
};

// Modal "Upgrade Firmware" dialog. Shows one list row per UpgradeGroup; selecting a row lets the
// user pick that group's upgrade method and firmware file. Also asks for the firmware version and
// optional firmware parameters. Pure UI: it uploads nothing, the caller does that after IDOK.
class CUpgradeDlg : public CDialogEx
{
public:
	// groups: device groups to upgrade (usually from BuildGroups), moved into m_groups;
	// parent: owner window. Each group must have at least one method.
	CUpgradeDlg(std::vector<UpgradeGroup> groups, CWnd* parent);

#ifdef AFX_DESIGN_TIME
	enum { IDD = IDD_UPGRADE };
#endif

	// results (valid after IDOK)
	std::vector<UpgradeGroup> m_groups;              // groups with the chosen method index and file per platform
	CString m_version;                               // firmware version entered by the user (trimmed, never empty)
	mj::Value m_params = mj::Value::MakeObject();    // firmware parameters to send, e.g. {"low_voltage_limit":11.5}; only non-empty fields

	// Groups the given devices by platform; methods = intersection of what the devices report.
	// Devices without a platform go to the "unknown" group; devices that report no methods and
	// groups whose intersection is empty fall back to the plain "flash" method.
	// Groups keep the order in which their platform first appears in devices. Pure function.
	static std::vector<UpgradeGroup> BuildGroups(const std::vector<DeviceInfo>& devices);

protected:
	// Creates the list columns, fills one row per group, sets the title and selects the first group.
	// Returns FALSE because focus is moved to the version box manually.
	virtual BOOL OnInitDialog();
	// Validates the version, every group's file and the parameter fields, fills m_version/m_params
	// and closes with IDOK. On a problem it shows a message, focuses the culprit and stays open.
	virtual void OnOK();
	// LVN_ITEMCHANGED on the group list: shows the newly selected group's method and file.
	afx_msg void OnGroupChanged(NMHDR* pNMHDR, LRESULT* pResult);
	// CBN_SELCHANGE on the method combo: stores the method for the current group; clears the
	// group's file when switching between executable and image methods.
	afx_msg void OnMethodChanged();
	// "Browse..." button: picks and validates a firmware file for the current group.
	afx_msg void OnBrowse();
	DECLARE_MESSAGE_MAP()

private:
	// Returns the index of the selected list row (= group index), or -1 if none is selected.
	int CurrentGroup() const;
	// Fills the method combo, file box and hint text for group index; disables the controls if
	// index is out of range. Sets m_updating so the resulting combo notifications are ignored.
	void ShowGroup(int index);
	// Refreshes the device count, method and file columns of list row index from m_groups.
	void UpdateRow(int index);
	// Checks that path is readable, 1 byte..32 MB, and - for executable methods - an executable
	// built for g's platform (via iot::DetectBinaryPlatform). Returns false with a user-facing
	// message in problem; returns true (problem untouched) if the file is acceptable.
	bool CheckFile(const UpgradeGroup& g, const CString& path, CString& problem) const;

	CListCtrl m_list;           // group list (IDC_UPG_LIST): platform, device count, method, file
	CComboBox m_method;         // upgrade method combo (IDC_UPG_METHOD) for the selected group
	bool m_updating = false;    // true while ShowGroup refills the controls, to ignore change notifications
};
