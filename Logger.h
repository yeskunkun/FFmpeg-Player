#pragma once
#ifndef LOGGER_H
#define LOGGER_H

#include <windows.h>
#include <stdarg.h>

#define LOGGER_THREAD_NAME_MAX 64
#define LOGGER_THREAD_STR_BUF  32

// ---- 文件输出队列 ----
#define LOG_FILE_QUEUE_CAP     4096   // 有界队列，满则丢弃
#define LOG_FILE_LINE_MAX      2300

typedef struct {
	DWORD tid;
	char  name[LOGGER_THREAD_STR_BUF];
} ThreadNameEntry;

class LoggerV1 {
private:
	char  minlevel[8];
	WORD  default_attr;
	bool  toConsole;

	ThreadNameEntry m_threadNames[LOGGER_THREAD_NAME_MAX];
	DWORD m_threadNameCount;

	// ---------- 文件输出 ----------
	bool  toFile;
	HANDLE m_file;
	HANDLE m_fileThread;
	CRITICAL_SECTION m_fileCs;
	CONDITION_VARIABLE m_fileCv;
	char  m_fileQueue[LOG_FILE_QUEUE_CAP][LOG_FILE_LINE_MAX];
	DWORD m_qHead, m_qTail, m_qCount;
	volatile LONG m_stopFile;
	volatile LONG m_dropped;
	WCHAR m_filePath[MAX_PATH];

	// ---------- 字符串工具 ----------
	static bool StrEq(const char* a, const char* b) {
		while (*a && *b) { if (*a != *b) return false; ++a; ++b; }
		return *a == *b;
	}
	static void StrCopy(char* dst, DWORD cap, const char* src) {
		if (cap == 0) return;
		DWORD i = 0;
		while (i + 1 < cap && src[i]) { dst[i] = src[i]; ++i; }
		dst[i] = '\0';
	}

	const char* LookupThreadName(DWORD tid) {
		for (DWORD i = 0; i < m_threadNameCount; i++)
			if (m_threadNames[i].tid == tid) return m_threadNames[i].name;
		return nullptr;
	}

	int LevelWeight(const char* lv) const {
		if (StrEq(lv, "TRACE")) return 0;
		if (StrEq(lv, "DEBUG")) return 1;
		if (StrEq(lv, "INFO"))  return 2;
		if (StrEq(lv, "WARN"))  return 3;
		if (StrEq(lv, "ERROR")) return 4;
		if (StrEq(lv, "FATAL")) return 5;
		return 7;
	}
	WORD LevelColor(const char* lv) const {
		if (StrEq(lv, "FATAL")) return FOREGROUND_RED;                              // 暗红
		if (StrEq(lv, "ERROR")) return FOREGROUND_RED | FOREGROUND_INTENSITY;       // 亮红
		if (StrEq(lv, "INFO"))  return FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE | FOREGROUND_INTENSITY;
		if (StrEq(lv, "WARN"))  return FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_INTENSITY;
		if (StrEq(lv, "DEBUG")) return FOREGROUND_GREEN | FOREGROUND_BLUE | FOREGROUND_INTENSITY;
		if (StrEq(lv, "TRACE")) return FOREGROUND_GREEN | FOREGROUND_INTENSITY;
		return default_attr;
	}

	static char* Write2(char* p, WORD v) {
		WORD val = v % 100;
		*p++ = char('0' + (val / 10) % 10);
		*p++ = char('0' + val % 10);
		return p;
	}
	static char* WriteU(char* p, DWORD v) {
		char tmp[12]; int n = 0;
		if (v == 0) tmp[n++] = '0';
		else { while (v) { tmp[n++] = char('0' + v % 10); v /= 10; } }
		while (n) *p++ = tmp[--n];
		return p;
	}

	// 生成 "[HH:MM:SS THREAD/TYPE] body\n"（ANSI）
	DWORD FormatLine(char* out, DWORD cap, const char* level, const char* body) {
		if (cap < 16) { if (cap) out[0] = '\0'; return 0; }
		SYSTEMTIME st; GetLocalTime(&st);
		char* p = out;
		char* end = out + cap - 2;
		*p++ = '[';
		p = Write2(p, st.wHour);   *p++ = ':';
		p = Write2(p, st.wMinute); *p++ = ':';
		p = Write2(p, st.wSecond);
		*p++ = ']';
		*p++ = ' ';
		*p++ = '[';

		DWORD tid = GetCurrentThreadId();
		const char* thrName = LookupThreadName(tid);
		if (thrName && thrName[0]) {
			const char* ns = thrName;
			while (*ns && p < end) *p++ = *ns++;
		}
		else {
			const char* ns = "TID-";
			while (*ns && p < end) *p++ = *ns++;
			p = WriteU(p, tid);
		}
		if (p < end) *p++ = '/';
		{ const char* t = level; while (*t && p < end) *p++ = *t++; }
		if (p < end) *p++ = ']';
		if (p < end) *p++ = ':';
		if (p < end) *p++ = ' ';
		{
			const char* b = body;
			while (*b && p < end) *p++ = *b++;
		}
		*p++ = '\n';
		*p = '\0';
		return (DWORD)(p - out);
	}

	// ---------- 文件后台线程 ----------
	static DWORD WINAPI FileThreadProc(LPVOID param) {
		LoggerV1* self = (LoggerV1*)param;
		self->FileLoop();
		return 0;
	}

	void FileLoop() {
		for (;;) {
			char line[LOG_FILE_LINE_MAX];
			DWORD len = 0;
			EnterCriticalSection(&m_fileCs);
			while (m_qCount == 0 && !m_stopFile) {
				SleepConditionVariableCS(&m_fileCv, &m_fileCs, 200);
			}
			if (m_stopFile && m_qCount == 0) {
				LeaveCriticalSection(&m_fileCs);
				break;
			}
			if (m_qCount > 0) {
				// 拷贝队首
				DWORD l = (DWORD)strlen(m_fileQueue[m_qHead]);
				if (l >= LOG_FILE_LINE_MAX) l = LOG_FILE_LINE_MAX - 1;
				memcpy(line, m_fileQueue[m_qHead], l);
				line[l] = '\0';
				len = l;
				m_qHead = (m_qHead + 1) % LOG_FILE_QUEUE_CAP;
				m_qCount--;
			}
			LeaveCriticalSection(&m_fileCs);

			if (len && m_file != INVALID_HANDLE_VALUE) {
				DWORD written = 0;
				WriteFile(m_file, line, len, &written, NULL);
				// 不每行 Flush，交给系统缓冲；崩溃时可能丢最后几行，可接受
			}
		}
	}

	// 入队（非阻塞；满则丢弃）
	void EnqueueFileLine(const char* line) {
		if (!toFile) return;
		EnterCriticalSection(&m_fileCs);
		if (m_qCount >= LOG_FILE_QUEUE_CAP) {
			InterlockedIncrement(&m_dropped);
		}
		else {
			DWORD l = (DWORD)strlen(line);
			if (l >= LOG_FILE_LINE_MAX) l = LOG_FILE_LINE_MAX - 1;
			memcpy(m_fileQueue[m_qTail], line, l);
			m_fileQueue[m_qTail][l] = '\0';
			m_qTail = (m_qTail + 1) % LOG_FILE_QUEUE_CAP;
			m_qCount++;
			WakeConditionVariable(&m_fileCv);
		}
		LeaveCriticalSection(&m_fileCs);
	}

	// 生成唯一文件名 YYYY-MM-DD-N.log
	bool BuildLogFilePath() {
		SYSTEMTIME st; GetLocalTime(&st);
		WCHAR date[16];
		wsprintfW(date, L"%04u-%02u-%02u", st.wYear, st.wMonth, st.wDay);
		for (int n = 1; n < 10000; ++n) {
			WCHAR cand[MAX_PATH];
			wsprintfW(cand, L"%s-%d.log", date, n);
			// 当前目录
			DWORD attr = GetFileAttributesW(cand);
			if (attr == INVALID_FILE_ATTRIBUTES) {
				lstrcpynW(m_filePath, cand, MAX_PATH);
				return true;
			}
		}
		return false;
	}

	void OpenFile() {
		if (!BuildLogFilePath()) return;
		m_file = CreateFileW(m_filePath, GENERIC_WRITE, FILE_SHARE_READ,
			NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
		if (m_file == INVALID_HANDLE_VALUE) {
			m_file = INVALID_HANDLE_VALUE;
			toFile = false;
		}
	}

	// ---------- 控制台输出（ANSI） ----------
	void ConsoleOutAnsi(const char* level, const char* body) {
		if (!toConsole) return;
		char line[2200];
		DWORD lineLen = FormatLine(line, sizeof(line), level, body);
		HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
		if (h != INVALID_HANDLE_VALUE && h != NULL) {
			CONSOLE_SCREEN_BUFFER_INFO csbi;
			WORD savedAttr = default_attr;
			bool haveSaved = GetConsoleScreenBufferInfo(h, &csbi) != FALSE;
			if (haveSaved) savedAttr = csbi.wAttributes;
			WORD color = LevelColor(level);
			if (color != default_attr) SetConsoleTextAttribute(h, color);
			DWORD written = 0;
			WriteConsoleA(h, line, lineLen, &written, NULL);
			if (color != default_attr && haveSaved) SetConsoleTextAttribute(h, savedAttr);
		}
		OutputDebugStringA(line);
	}

	// ---------- 宽字符控制台 ----------
	void ConsoleOutWide(const WCHAR* level, const WCHAR* body) {
		if (!toConsole) return;
		SYSTEMTIME st; GetLocalTime(&st);
		WCHAR line[2200];
		WCHAR* p = line;
		WCHAR* end = line + (sizeof(line) / sizeof(WCHAR)) - 2;
		*p++ = L'[';
		auto W2 = [](WCHAR* q, WORD v) {
			WORD val = v % 100;
			*q++ = (WCHAR)(L'0' + (val / 10) % 10);
			*q++ = (WCHAR)(L'0' + val % 10);
			return q;
			};
		p = W2(p, st.wHour);   *p++ = L':';
		p = W2(p, st.wMinute); *p++ = L':';
		p = W2(p, st.wSecond);
		*p++ = L']';
		*p++ = L' ';
		*p++ = L'[';
		DWORD tid = GetCurrentThreadId();
		const char* thrName = LookupThreadName(tid);
		if (thrName && thrName[0]) {
			const char* ns = thrName;
			while (*ns && p < end) *p++ = (WCHAR)(unsigned char)*ns++;
		}
		else {
			const WCHAR* ns = L"TID-";
			while (*ns && p < end) *p++ = *ns++;
			WCHAR tmp[12]; int n = 0; DWORD v = tid;
			if (!v) tmp[n++] = L'0';
			else { while (v) { tmp[n++] = (WCHAR)(L'0' + v % 10); v /= 10; } }
			while (n && p < end) *p++ = tmp[--n];
		}
		if (p < end) *p++ = L'/';
		{ const WCHAR* t = level; while (*t && p < end) *p++ = *t++; }
		if (p < end) *p++ = L']';
		if (p < end) *p++ = L':';
		if (p < end) *p++ = L' ';
		{ const WCHAR* b = body; while (*b && p < end) *p++ = *b++; }
		*p++ = L'\n'; *p = L'\0';
		DWORD lineLen = (DWORD)(p - line);

		HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
		if (h != INVALID_HANDLE_VALUE && h != NULL) {
			CONSOLE_SCREEN_BUFFER_INFO csbi;
			WORD savedAttr = default_attr;
			bool haveSaved = GetConsoleScreenBufferInfo(h, &csbi) != FALSE;
			if (haveSaved) savedAttr = csbi.wAttributes;
			char lvA[8] = { 0 };
			for (int i = 0; i < 7 && level[i]; ++i) lvA[i] = (char)level[i];
			SetConsoleTextAttribute(h, LevelColor(lvA));
			DWORD written = 0;
			WriteConsoleW(h, line, lineLen, &written, NULL);
			if (haveSaved) SetConsoleTextAttribute(h, savedAttr);
		}
		// 调试器 + 文件：宽转 ANSI（文件统一 ANSI）
		{
			char ansi[2200 * 4];
			int r = WideCharToMultiByte(CP_ACP, 0, line, (int)lineLen, ansi, (int)sizeof(ansi) - 1, NULL, NULL);
			if (r < 0) r = 0;
			ansi[r] = '\0';
			OutputDebugStringA(ansi);
			EnqueueFileLine(ansi);
		}
	}

	void LogV(const char* level, const char* fmt, va_list args) {
		if (LevelWeight(level) < LevelWeight(minlevel)) return;
		char body[2048];
		body[0] = '\0';
		wvsprintfA(body, fmt, args);
		ConsoleOutAnsi(level, body);
		// 文件：同一格式
		char line[LOG_FILE_LINE_MAX];
		DWORD len = FormatLine(line, sizeof(line), level, body);
		if (len) EnqueueFileLine(line);
	}

	void LogVW(const WCHAR* level, const WCHAR* fmt, va_list args) {
		char lvA[8] = { 0 };
		for (int i = 0; i < 7 && level[i]; ++i) lvA[i] = (char)level[i];
		if (LevelWeight(lvA) < LevelWeight(minlevel)) return;
		WCHAR body[1024];
		body[0] = L'\0';
		wvsprintfW(body, fmt, args);
		ConsoleOutWide(level, body);
	}

public:
	LoggerV1()
		: default_attr(FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE),
		toConsole(true),
		m_threadNameCount(0U),
		toFile(false),
		m_file(INVALID_HANDLE_VALUE),
		m_fileThread(NULL),
		m_qHead(0), m_qTail(0), m_qCount(0),
		m_stopFile(0), m_dropped(0)
	{
		StrCopy(minlevel, sizeof(minlevel), "TRACE");
		ZeroMemory(m_threadNames, sizeof(m_threadNames));
		ZeroMemory(m_filePath, sizeof(m_filePath));
		InitializeCriticalSection(&m_fileCs);
		InitializeConditionVariable(&m_fileCv);
	}

	~LoggerV1() {
		if (toFile) {
			InterlockedExchange(&m_stopFile, 1);
			WakeAllConditionVariable(&m_fileCv);
			if (m_fileThread) {
				WaitForSingleObject(m_fileThread, 3000);
				CloseHandle(m_fileThread);
				m_fileThread = NULL;
			}
			if (m_file != INVALID_HANDLE_VALUE) {
				FlushFileBuffers(m_file);
				CloseHandle(m_file);
				m_file = INVALID_HANDLE_VALUE;
			}
		}
		DeleteCriticalSection(&m_fileCs);
	}

	void SetLevel(const char* lv) {
		if (!lv) return;
		StrCopy(minlevel, sizeof(minlevel), lv);
	}

	void SetName(const char* name) {
		if (!name) return;
		DWORD tid = GetCurrentThreadId();
		for (DWORD i = 0; i < m_threadNameCount; i++) {
			if (m_threadNames[i].tid == tid) {
				StrCopy(m_threadNames[i].name, LOGGER_THREAD_STR_BUF, name);
				return;
			}
		}
		if (m_threadNameCount >= LOGGER_THREAD_NAME_MAX) return;
		m_threadNames[m_threadNameCount].tid = tid;
		StrCopy(m_threadNames[m_threadNameCount].name, LOGGER_THREAD_STR_BUF, name);
		m_threadNameCount++;
	}

	// ---------- 文件开关 ----------
	// 在调用任何日志前设置；开启后启动后台线程
	void EnableFile(bool on = true) {
		if (on == toFile) return;
		if (on) {
			OpenFile();
			if (m_file == INVALID_HANDLE_VALUE) return; // 打开失败保持关闭
			toFile = true;
			m_stopFile = 0;
			m_fileThread = CreateThread(NULL, 0, &LoggerV1::FileThreadProc, this, 0, NULL);
		}
		else {
			toFile = false;
			InterlockedExchange(&m_stopFile, 1);
			WakeAllConditionVariable(&m_fileCv);
			if (m_fileThread) {
				WaitForSingleObject(m_fileThread, 3000);
				CloseHandle(m_fileThread);
				m_fileThread = NULL;
			}
			if (m_file != INVALID_HANDLE_VALUE) {
				FlushFileBuffers(m_file);
				CloseHandle(m_file);
				m_file = INVALID_HANDLE_VALUE;
			}
		}
	}
	bool IsFileEnabled() const { return toFile; }
	const WCHAR* FilePath() const { return m_filePath; }
	LONG DroppedCount() const { return m_dropped; }

	// ---------- ANSI 接口 ----------
	void Log(const char* level, const char* fmt, ...) { va_list ap; va_start(ap, fmt); LogV(level, fmt, ap); va_end(ap); }
	void trace(const char* fmt, ...) { va_list ap; va_start(ap, fmt); LogV("TRACE", fmt, ap); va_end(ap); }
	void debug(const char* fmt, ...) { va_list ap; va_start(ap, fmt); LogV("DEBUG", fmt, ap); va_end(ap); }
	void info(const char* fmt, ...) { va_list ap; va_start(ap, fmt); LogV("INFO", fmt, ap); va_end(ap); }
	void warn(const char* fmt, ...) { va_list ap; va_start(ap, fmt); LogV("WARN", fmt, ap); va_end(ap); }
	void error(const char* fmt, ...) { va_list ap; va_start(ap, fmt); LogV("ERROR", fmt, ap); va_end(ap); }
	void fatal(const char* fmt, ...) { va_list ap; va_start(ap, fmt); LogV("FATAL", fmt, ap); va_end(ap); }

	// ---------- 宽字符接口 ----------
	void Log(const WCHAR* level, const WCHAR* fmt, ...) { va_list ap; va_start(ap, fmt); LogVW(level, fmt, ap); va_end(ap); }
	void trace(const WCHAR* fmt, ...) { va_list ap; va_start(ap, fmt); LogVW(L"TRACE", fmt, ap); va_end(ap); }
	void debug(const WCHAR* fmt, ...) { va_list ap; va_start(ap, fmt); LogVW(L"DEBUG", fmt, ap); va_end(ap); }
	void info(const WCHAR* fmt, ...) { va_list ap; va_start(ap, fmt); LogVW(L"INFO", fmt, ap); va_end(ap); }
	void warn(const WCHAR* fmt, ...) { va_list ap; va_start(ap, fmt); LogVW(L"WARN", fmt, ap); va_end(ap); }
	void error(const WCHAR* fmt, ...) { va_list ap; va_start(ap, fmt); LogVW(L"ERROR", fmt, ap); va_end(ap); }
	void fatal(const WCHAR* fmt, ...) { va_list ap; va_start(ap, fmt); LogVW(L"FATAL", fmt, ap); va_end(ap); }
};

inline LoggerV1 LOGGER;

#endif // LOGGER_H