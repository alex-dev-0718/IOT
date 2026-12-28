// ConsoleDlg.h : modeless window showing a device's simulated console (live output + device commands).
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Private messages posted by the console worker thread to the console window (UI thread).
// lParam is a heap-allocated CString*; the handler takes ownership and deletes it
// (OnDestroy deletes any that are still queued when the window closes).
#define WM_APP_CONSOLE_TEXT   (WM_APP + 20)   // lParam: CString* (lines to append)
#define WM_APP_CONSOLE_STATUS (WM_APP + 21)   // lParam: CString* (status line)

// Connection settings copied from the main window so the console's own worker thread can create
// its own ManagerClient (ManagerClient is not thread-safe and cannot be shared).
struct ConsoleConnection {
	std::vector<std::string> servers;        // preferred servers (current server first)
	std::vector<std::string> knownServers;   // servers learned earlier, tried after the preferred ones
	std::string key;                         // manager key (X-Api-Key)
	bool insecure = false;                   // accept invalid TLS certificates
};

// Modeless window for one device's simulated console. The UI thread shows output and queues
// typed commands; a private worker thread does all network I/O (open session, poll output every
// ~0.7 s, send commands) and reports back with WM_APP_CONSOLE_TEXT / WM_APP_CONSOLE_STATUS.
// Several console windows can be open at once, each with its own thread and ManagerClient.
class CConsoleDlg : public CDialogEx
{
public:
	// Creates the window; it deletes itself when closed.
	// Call on the UI thread. parent: currently unused (the window is owned by the desktop so it
	// can stay open independently of the main window); deviceId/tag: device to attach to (tag is
	// only shown in the title); conn: connection settings, copied.
	// Returns the shown window, or nullptr if creation failed. Do not delete the returned pointer.
	static CConsoleDlg* Open(CWnd* parent, const std::string& deviceId, const std::string& tag, const ConsoleConnection& conn);

#ifdef AFX_DESIGN_TIME
	enum { IDD = IDD_CONSOLE };
#endif

protected:
	// Stores the device and connection data; the window itself is created by Open().
	// Protected so instances can only be created on the heap through Open() (self-deleting).
	CConsoleDlg(const std::string& deviceId, const std::string& tag, const ConsoleConnection& conn);
	// Nothing to clean up here: the worker thread is already joined in OnDestroy.
	virtual ~CConsoleDlg();
	// UI thread: sets up font, title and layout, then starts the worker thread.
	// Returns FALSE because focus is set to the command box manually.
	virtual BOOL OnInitDialog();
	// Enter key / default button: sends the typed command instead of closing the dialog.
	virtual void OnOK();
	// Esc / close button: destroys the modeless window (EndDialog must not be used here).
	virtual void OnCancel();
	// Called after the window is gone: deletes this object (modeless self-deleting pattern).
	virtual void PostNcDestroy();
	// UI thread: handles Up/Down in the command box to browse the command history; returns TRUE
	// if the key was consumed, otherwise defers to the base class.
	virtual BOOL PreTranslateMessage(MSG* pMsg);

	// "Send" button (and Enter): takes the command text, records it in the history and either
	// handles it locally (clear/cls) or queues it for the worker thread. UI thread.
	afx_msg void OnSend();
	// WM_SIZE: re-layouts the controls unless the window is minimized.
	afx_msg void OnSize(UINT nType, int cx, int cy);
	// WM_GETMINMAXINFO: enforces a minimum window size (420 x 260 pixels).
	afx_msg void OnGetMinMaxInfo(MINMAXINFO* lpMMI);
	// WM_DESTROY: stops and joins the worker thread, then frees undelivered posted strings.
	// Blocks the UI thread until the worker's current HTTP request (up to ~10 s) finishes.
	afx_msg void OnDestroy();
	// WM_APP_CONSOLE_TEXT: appends the posted text (takes ownership of the CString*) to the output.
	afx_msg LRESULT OnConsoleText(WPARAM, LPARAM lParam);
	// WM_APP_CONSOLE_STATUS: shows the posted text (takes ownership of the CString*) in the status line.
	afx_msg LRESULT OnConsoleStatus(WPARAM, LPARAM lParam);
	DECLARE_MESSAGE_MAP()

private:
	// Worker thread body: opens the console session, then loops sending queued commands and
	// polling new output until m_quit is set. Communicates with the UI only through Post().
	void Worker();
	// Thread-safe: posts msg with a heap copy of text to this window; frees the copy if posting fails
	// (e.g. the window is already gone).
	void Post(UINT msg, const CString& text);
	// UI thread: positions status line, output box, command box and Send button for the client size.
	void Layout();

	std::string m_deviceId;                  // device this console is attached to (read by both threads, never changed)
	std::string m_tag;                       // device tag, only used for the window title
	ConsoleConnection m_conn;                // connection settings for the worker's ManagerClient (read-only)
	CFont m_font;                            // monospaced Consolas font for output and command boxes
	CEdit m_output;                          // read-only multi-line output box (UI thread only)
	std::thread m_thread;                    // worker thread, started in OnInitDialog, joined in OnDestroy
	std::mutex m_mutex;                      // protects m_pending; also used for the worker's waits
	std::condition_variable m_cv;            // wakes the worker early when a command is queued or on quit
	std::deque<std::string> m_pending;       // commands waiting to be sent
	std::atomic<bool> m_quit{ false };       // set by the UI thread to stop the worker loop
	std::vector<CString> m_history;          // previously sent commands, oldest first, no adjacent duplicates (UI thread)
	int m_historyPos = 0;                    // current history index; == m_history.size() means "new empty line"
	bool m_layoutReady = false;              // true once controls exist, so WM_SIZE before that is ignored
};
