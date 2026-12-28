// ConsoleDlg.h : modeless window showing a device's simulated console (live output + device commands).
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define WM_APP_CONSOLE_TEXT   (WM_APP + 20)   // lParam: CString* (lines to append)
#define WM_APP_CONSOLE_STATUS (WM_APP + 21)   // lParam: CString* (status line)

struct ConsoleConnection {
	std::vector<std::string> servers;        // preferred servers (current server first)
	std::vector<std::string> knownServers;
	std::string key;
	bool insecure = false;
};

class CConsoleDlg : public CDialogEx
{
public:
	// Creates the window; it deletes itself when closed.
	static CConsoleDlg* Open(CWnd* parent, const std::string& deviceId, const std::string& tag, const ConsoleConnection& conn);

#ifdef AFX_DESIGN_TIME
	enum { IDD = IDD_CONSOLE };
#endif

protected:
	CConsoleDlg(const std::string& deviceId, const std::string& tag, const ConsoleConnection& conn);
	virtual ~CConsoleDlg();
	virtual BOOL OnInitDialog();
	virtual void OnOK();
	virtual void OnCancel();
	virtual void PostNcDestroy();
	virtual BOOL PreTranslateMessage(MSG* pMsg);

	afx_msg void OnSend();
	afx_msg void OnSize(UINT nType, int cx, int cy);
	afx_msg void OnGetMinMaxInfo(MINMAXINFO* lpMMI);
	afx_msg void OnDestroy();
	afx_msg LRESULT OnConsoleText(WPARAM, LPARAM lParam);
	afx_msg LRESULT OnConsoleStatus(WPARAM, LPARAM lParam);
	DECLARE_MESSAGE_MAP()

private:
	void Worker();
	void Post(UINT msg, const CString& text);
	void Layout();

	std::string m_deviceId;
	std::string m_tag;
	ConsoleConnection m_conn;
	CFont m_font;
	CEdit m_output;
	std::thread m_thread;
	std::mutex m_mutex;
	std::condition_variable m_cv;
	std::deque<std::string> m_pending;       // commands waiting to be sent
	std::atomic<bool> m_quit{ false };
	std::vector<CString> m_history;
	int m_historyPos = 0;
	bool m_layoutReady = false;
};
