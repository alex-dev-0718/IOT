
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

// Messages posted from the network worker thread to the dialog (handled on the UI thread).
// The worker allocates the lParam object with new; the UI handler takes ownership and deletes it.
// If PostMessage fails (window gone) the sender deletes it; OnDestroy frees any still queued.
#define WM_APP_DEVICES  (WM_APP + 1)   // lParam: DevicesResult*
#define WM_APP_LOG      (WM_APP + 2)   // lParam: CString*, wParam: 1 = also set connection status line

// Result of one device-list refresh, built on the worker thread and handed to
// the UI thread via WM_APP_DEVICES (see QueueRefresh / OnDevicesResult).
struct DevicesResult {
	bool ok = false;                        // true if GetDevices succeeded
	std::string error;                      // error text when ok == false
	std::string serverUrl;                  // server the client is connected to (empty = none)
	std::string serverName;                 // display name reported by that server
	std::vector<DeviceInfo> devices;        // device list returned by the server
	std::vector<std::string> knownServers;  // all servers the client knows about (for persistence)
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
	// UI controls (UI thread only). All members below without a note are used only on the UI thread.
	HICON m_hIcon;                       // application icon shown in the title bar / taskbar
	CListCtrl m_list;                    // device list (one row per device, columns = enum Column in the .cpp)
	CListBox m_log;                      // activity log, capped at 500 lines (AddLog)
	CProgressCtrl m_progress;            // firmware/plugin progress of the first selected device
	CComboBox m_pluginCombo;             // plugins installed on the selected devices (for "Remove Plugin")

	LocalDb m_db;                        // local SQLite cache: device snapshot + settings (UI thread only)
	std::vector<DeviceInfo> m_devices;   // rows currently shown in the list (index == list row)
	bool m_liveData = false;             // false when the list shows cached local DB data

	// network worker (single thread, FIFO job queue)
	ManagerClient m_client;              // touched only by the worker thread
	std::thread m_worker;                // the worker thread; runs the jobs in m_jobs one after another
	std::mutex m_mutex;                  // guards m_jobs and m_quit
	std::condition_variable m_cv;        // wakes the worker when a job is queued or m_quit is set
	std::deque<std::function<void()>> m_jobs;   // pending jobs, executed in FIFO order on the worker
	bool m_quit = false;                 // set (under m_mutex) by StopWorker to end the worker loop
	std::atomic<bool> m_refreshPending{ false };   // a refresh job is queued/running; prevents piling up refreshes (set on UI, cleared on worker)
	bool m_connectRequested = false;     // true once the user/startup asked to connect; false pauses live refresh (local DB view)
	bool m_lastRefreshOk = true;         // result of the last refresh; false slows the timer-driven retries
	int m_failTicks = 0;                 // timer ticks counted while refreshes fail (retry every 5th tick)
	std::vector<std::string> m_knownServers;   // discovered servers, persisted in the local DB
	std::string m_currentServer;                // server used by the last successful refresh
	std::vector<HWND> m_consoles;               // open device console windows

	// layout anchoring
	// One resizable control: its rectangle at the initial dialog size and how it follows the
	// dialog's growth (move right/down, stretch width/height). See SetupAnchors / OnSize.
	struct Anchor { UINT id; CRect rect; bool moveX, moveY, sizeX, sizeY; };
	std::vector<Anchor> m_anchors;       // anchored controls, filled once by SetupAnchors
	CSize m_initialClient;               // client size at startup; reference for OnSize and the minimum window size

	// Worker thread management and messaging (see the .cpp for thread rules).
	void StartWorker();
	void StopWorker();
	void PostJob(std::function<void()> job);
	void PostLog(const CString& text, bool status = false);
	void QueueRefresh();
	void QueueConnect(bool forceScan);
	// Device list / UI helpers (UI thread).
	void ApplyDevices(const std::vector<DeviceInfo>& devices, bool live);
	void FillRow(int row, const DeviceInfo& d);
	void UpdateProgressForSelection();
	void UpdatePluginCombo();
	std::vector<std::string> SelectedIds() const;
	void AddLog(const CString& text);
	// Settings persisted in the local DB (server list, encrypted manager key, insecure flag).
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
