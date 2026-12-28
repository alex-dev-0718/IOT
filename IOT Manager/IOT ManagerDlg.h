
// IOT ManagerDlg.h : header file
//

#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "LocalDb.h"
#include "ManagerClient.h"

// Messages posted from the network worker thread to the dialog.
#define WM_APP_DEVICES  (WM_APP + 1)   // lParam: DevicesResult*
#define WM_APP_LOG      (WM_APP + 2)   // lParam: CString*, wParam: 1 = also set connection status line

struct DevicesResult {
	bool ok = false;
	std::string error;
	std::string serverUrl;
	std::string serverName;
	std::vector<DeviceInfo> devices;
	std::vector<std::string> knownServers;
};

// CIOTManagerDlg dialog
class CIOTManagerDlg : public CDialogEx
{
// Construction
public:
	CIOTManagerDlg(CWnd* pParent = nullptr);	// standard constructor

// Dialog Data
#ifdef AFX_DESIGN_TIME
	enum { IDD = IDD_IOT_MANAGER_DIALOG };
#endif

	protected:
	virtual void DoDataExchange(CDataExchange* pDX);	// DDX/DDV support


// Implementation
protected:
	HICON m_hIcon;
	CListCtrl m_list;
	CListBox m_log;
	CProgressCtrl m_progress;
	CComboBox m_pluginCombo;

	LocalDb m_db;
	std::vector<DeviceInfo> m_devices;   // rows currently shown in the list
	bool m_liveData = false;             // false when the list shows cached local DB data

	// network worker (single thread, FIFO job queue)
	ManagerClient m_client;              // touched only by the worker thread
	std::thread m_worker;
	std::mutex m_mutex;
	std::condition_variable m_cv;
	std::deque<std::function<void()>> m_jobs;
	bool m_quit = false;
	std::atomic<bool> m_refreshPending{ false };
	bool m_connectRequested = false;
	bool m_lastRefreshOk = true;
	int m_failTicks = 0;
	std::vector<std::string> m_knownServers;   // discovered servers, persisted in the local DB
	std::string m_currentServer;                // server used by the last successful refresh
	std::vector<HWND> m_consoles;               // open device console windows

	// layout anchoring
	struct Anchor { UINT id; CRect rect; bool moveX, moveY, sizeX, sizeY; };
	std::vector<Anchor> m_anchors;
	CSize m_initialClient;

	void StartWorker();
	void StopWorker();
	void PostJob(std::function<void()> job);
	void PostLog(const CString& text, bool status = false);
	void QueueRefresh();
	void QueueConnect(bool forceScan);
	void ApplyDevices(const std::vector<DeviceInfo>& devices, bool live);
	void FillRow(int row, const DeviceInfo& d);
	void UpdateProgressForSelection();
	void UpdatePluginCombo();
	std::vector<std::string> SelectedIds() const;
	void AddLog(const CString& text);
	void LoadSettings();
	void SaveSettings();
	void SetupAnchors();

	// Generated message map functions
	virtual BOOL OnInitDialog();
	virtual void OnOK();
	afx_msg void OnSysCommand(UINT nID, LPARAM lParam);
	afx_msg void OnPaint();
	afx_msg HCURSOR OnQueryDragIcon();
	afx_msg void OnDestroy();
	afx_msg void OnTimer(UINT_PTR nIDEvent);
	afx_msg void OnSize(UINT nType, int cx, int cy);
	afx_msg void OnGetMinMaxInfo(MINMAXINFO* lpMMI);
	afx_msg void OnBnClickedConnect();
	afx_msg void OnBnClickedRefresh();
	afx_msg void OnBnClickedSetTag();
	afx_msg void OnBnClickedUpgrade();
	afx_msg void OnBnClickedUninstall();
	afx_msg void OnBnClickedDelete();
	afx_msg void OnBnClickedSaveLocal();
	afx_msg void OnBnClickedLoadLocal();
	afx_msg void OnBnClickedInstallPlugin();
	afx_msg void OnBnClickedRemovePlugin();
	afx_msg void OnBnClickedConsole();
	afx_msg void OnListItemChanged(NMHDR* pNMHDR, LRESULT* pResult);
	afx_msg LRESULT OnDevicesResult(WPARAM wParam, LPARAM lParam);
	afx_msg LRESULT OnLogMessage(WPARAM wParam, LPARAM lParam);
	DECLARE_MESSAGE_MAP()
};
