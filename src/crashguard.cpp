#include "crashguard.h"

#include "build_info.h"
#include "paths.h"

#include <atomic>
#include <cstdio>

#include <Windows.h>

namespace dlssdx11::crashguard
{
	namespace
	{
		// PER THREAD, since P4-028 - ported from the Wildlands sibling, where WL-019 proved the
		// point. The breadcrumb used to be one global written by every handler on every thread, and
		// on this engine that is the render thread and several deferred-context recorders all
		// storing into the same word, plus a shared fetch_add, at ~2 600 draw/map/unmap events a
		// frame (run 25). Two things were wrong with that. The crash report's "last handler" then
		// names whichever handler fired LAST ANYWHERE - in practice the most frequent one - rather
		// than the one on the thread that faulted: Wildlands' ~hourly crash reported "draw" and it
		// happened in update_buffer_region on a recorder thread. And a word hammered from many cores
		// is a contended cache line on the hottest paths this add-on has (draw, map, unmap).
		// Thread-local storage has neither problem: no atomics, no sharing, and the filter runs on
		// the faulting thread, so what it reads is that thread's own trail.
		thread_local const char *t_breadcrumb       = "<none>";
		thread_local uint32_t    t_breadcrumb_count = 0;

		LPTOP_LEVEL_EXCEPTION_FILTER s_previous_filter = nullptr;

		// The report's path, built once off the crash path. Formatting it inside the filter meant
		// a first call into paths:: (which allocates) from a thread that may have faulted inside
		// the heap, and a wsprintf into a fixed MAX_PATH buffer from a game path of any length.
		wchar_t s_crash_path[MAX_PATH * 2] = {};

		// Set while the filter runs. A filter that displaced us and chains to its own predecessor
		// - us - would otherwise recurse until the stack ran out.
		std::atomic<bool> s_in_filter { false };

		void prepare_crash_path()
		{
			if (s_crash_path[0] != L'\0')
				return;
			_snwprintf_s(s_crash_path, _TRUNCATE, L"%s\\ACOrigins-DLSS.crash.log", paths::game_dir());
		}

		// Raw Win32 only. No CRT file streams, no critical section, no allocation - anything that
		// can block or fault here loses the evidence.
		void write_crash_line(HANDLE file, const char *text)
		{
			DWORD written = 0;
			WriteFile(file, text, static_cast<DWORD>(lstrlenA(text)), &written, nullptr);
		}

		const char *exception_name(DWORD code)
		{
			switch (code)
			{
			case EXCEPTION_ACCESS_VIOLATION:      return "ACCESS_VIOLATION";
			case EXCEPTION_ILLEGAL_INSTRUCTION:   return "ILLEGAL_INSTRUCTION";
			case EXCEPTION_PRIV_INSTRUCTION:      return "PRIV_INSTRUCTION";
			case EXCEPTION_INT_DIVIDE_BY_ZERO:    return "INT_DIVIDE_BY_ZERO";
			case EXCEPTION_STACK_OVERFLOW:        return "STACK_OVERFLOW";
			case EXCEPTION_IN_PAGE_ERROR:         return "IN_PAGE_ERROR";
			case EXCEPTION_DATATYPE_MISALIGNMENT: return "DATATYPE_MISALIGNMENT";
			case EXCEPTION_NONCONTINUABLE_EXCEPTION: return "NONCONTINUABLE";
			default:                              return "other";
			}
		}

		// "module+offset" for any code address, into a caller-supplied buffer. The base name only:
		// a full path per frame would push the line past what wsprintf can hold, and the faulting
		// module's full path is printed once above the walk.
		void describe_address(const void *address, char *out, int out_size)
		{
			HMODULE module = nullptr;
			if (GetModuleHandleExA(
					GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					static_cast<LPCSTR>(address), &module) && module != nullptr)
			{
				char path[MAX_PATH] = "";
				GetModuleFileNameA(module, path, MAX_PATH);
				const char *base = path;
				for (const char *p = path; *p != '\0'; ++p)
					if (*p == '\\' || *p == '/')
						base = p + 1;
				const uintptr_t offset = reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(module);
				wsprintfA(out, "%s+0x%X", base, static_cast<unsigned>(offset));
			}
			else
			{
				wsprintfA(out, "%p (no module)", address);
			}
			out[out_size - 1] = '\0';
		}

		// The bytes at the faulting instruction, or nothing if they cannot be read - a fault ON an
		// unmapped RIP is one of the shapes this exists to report, and reading it would fault again
		// inside the filter. No C++ objects in a function that uses __try.
		bool read_code_bytes(const void *rip, unsigned char *out, size_t count) noexcept
		{
			__try
			{
				memcpy(out, rip, count);
				return true;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return false;
			}
		}

		// Walks the faulting thread's stack from the exception context with the OS unwinder - no
		// dbghelp, no symbols, nothing that allocates. Module+offset per frame is what the PDB in
		// the repo turns back into a function name. Guarded: a corrupt stack must produce a short
		// walk, not a second crash inside the crash handler.
		void write_stack_walk(HANDLE file, const CONTEXT *fault_context) noexcept
		{
			CONTEXT ctx = *fault_context;
			char line[256];
			char where[MAX_PATH + 32];

			__try
			{
				for (int frame = 0; frame < 32; ++frame)
				{
					if (ctx.Rip == 0)
						break;

					describe_address(reinterpret_cast<const void *>(ctx.Rip), where, sizeof(where));
					wsprintfA(line, "  #%02d %s\r\n", frame, where);
					write_crash_line(file, line);

					DWORD64 image_base = 0;
					RUNTIME_FUNCTION *function = RtlLookupFunctionEntry(ctx.Rip, &image_base, nullptr);
					if (function == nullptr)
					{
						// A leaf function, or code with no unwind data: the return address is at RSP.
						ctx.Rip = *reinterpret_cast<const DWORD64 *>(ctx.Rsp);
						ctx.Rsp += 8;
						continue;
					}

					void   *handler_data = nullptr;
					DWORD64 establisher  = 0;
					RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, ctx.Rip, function, &ctx,
						&handler_data, &establisher, nullptr);
				}
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				write_crash_line(file, "  (stack walk faulted - the frames above are what survived)\r\n");
			}
		}

		// Writes the report. Whatever happens in here, the caller hands the exception on exactly as
		// it would have without us.
		void write_report(EXCEPTION_POINTERS *info)
		{
			// Normally built by rearm(), which addon.cpp calls at the first init_device. A crash
			// earlier than that still gets a report, at the old price of building the path here.
			prepare_crash_path();

			const HANDLE file = CreateFileW(s_crash_path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
				CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (file == INVALID_HANDLE_VALUE)
				return;

			const void *address = info->ExceptionRecord->ExceptionAddress;
			const DWORD code    = info->ExceptionRecord->ExceptionCode;

			// The decisive question: whose code faulted? An address inside our .addon64 means the
			// bug is ours. Anywhere else and we are looking at a victim, not a culprit.
			char  module_path[MAX_PATH] = "<unknown>";
			void *module_base           = nullptr;
			HMODULE module              = nullptr;
			if (GetModuleHandleExA(
					GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					static_cast<LPCSTR>(address), &module) && module != nullptr)
			{
				GetModuleFileNameA(module, module_path, MAX_PATH);
				module_base = module;
			}

			char line[1024];
			write_crash_line(file, "=== ACOrigins-DLSS crash report ===\r\n");

			wsprintfA(line, "build          : %s (%s %s)\r\n", DLSSDX11_BUILD, __DATE__, __TIME__);
			write_crash_line(file, line);

			// This THREAD's trail. A handler named here ran on the thread that faulted; the
			// count says how deep into the session that thread was.
			const char *crumb = t_breadcrumb;
			wsprintfA(line, "last handler   : %s  (after %u handler entries on the faulting thread %u)\r\n",
				crumb != nullptr ? crumb : "<null>", static_cast<unsigned>(t_breadcrumb_count),
				static_cast<unsigned>(GetCurrentThreadId()));
			write_crash_line(file, line);

			wsprintfA(line, "exception      : 0x%08X %s\r\n", code, exception_name(code));
			write_crash_line(file, line);

			wsprintfA(line, "address        : 0x%p\r\n", address);
			write_crash_line(file, line);

			wsprintfA(line, "faulting module: %s\r\n", module_path);
			write_crash_line(file, line);

			if (module_base != nullptr)
			{
				const uintptr_t offset = reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(module_base);
				wsprintfA(line, "module base    : 0x%p  (fault at +0x%X)\r\n", module_base, static_cast<unsigned>(offset));
				write_crash_line(file, line);
			}

			if (code == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord->NumberParameters >= 2)
			{
				const ULONG_PTR operation = info->ExceptionRecord->ExceptionInformation[0];
				const ULONG_PTR bad_addr  = info->ExceptionRecord->ExceptionInformation[1];
				// A page-aligned address (ends in 000) under a READ is the signature of a
				// fixed-size read running off the end of a smaller allocation - WL-019's crash -
				// where a dead pointer faults at an arbitrary address and a null one at a small
				// constant offset. Said here so the reader does not have to know it.
				wsprintfA(line, "access violation: %s at 0x%p%s\r\n",
					operation == 0 ? "READ" : (operation == 1 ? "WRITE" : "EXECUTE"),
					reinterpret_cast<void *>(bad_addr),
					(operation == 0 && (bad_addr & 0xFFF) == 0 && bad_addr != 0)
						? "   <-- page boundary: a read ran off the end of an allocation"
						: "");
				write_crash_line(file, line);
			}

			// The registers and the instruction. A user got these out of a third-party crash log
			// once and diagnosed the ~hourly crash from them; this report should never have needed
			// the help. wsprintf has no 64-bit integer format, so every register goes through %p.
			const CONTEXT *ctx = info->ContextRecord;
			if (ctx != nullptr)
			{
				write_crash_line(file, "registers      :\r\n");
				wsprintfA(line, "  rip=%p rsp=%p rbp=%p\r\n",
					reinterpret_cast<void *>(ctx->Rip), reinterpret_cast<void *>(ctx->Rsp), reinterpret_cast<void *>(ctx->Rbp));
				write_crash_line(file, line);
				wsprintfA(line, "  rax=%p rbx=%p rcx=%p rdx=%p\r\n",
					reinterpret_cast<void *>(ctx->Rax), reinterpret_cast<void *>(ctx->Rbx), reinterpret_cast<void *>(ctx->Rcx), reinterpret_cast<void *>(ctx->Rdx));
				write_crash_line(file, line);
				wsprintfA(line, "  rsi=%p rdi=%p r8 =%p r9 =%p\r\n",
					reinterpret_cast<void *>(ctx->Rsi), reinterpret_cast<void *>(ctx->Rdi), reinterpret_cast<void *>(ctx->R8), reinterpret_cast<void *>(ctx->R9));
				write_crash_line(file, line);
				wsprintfA(line, "  r10=%p r11=%p r12=%p r13=%p\r\n",
					reinterpret_cast<void *>(ctx->R10), reinterpret_cast<void *>(ctx->R11), reinterpret_cast<void *>(ctx->R12), reinterpret_cast<void *>(ctx->R13));
				write_crash_line(file, line);
				wsprintfA(line, "  r14=%p r15=%p\r\n",
					reinterpret_cast<void *>(ctx->R14), reinterpret_cast<void *>(ctx->R15));
				write_crash_line(file, line);

				unsigned char bytes[16] = {};
				if (read_code_bytes(reinterpret_cast<const void *>(ctx->Rip), bytes, sizeof(bytes)))
				{
					char *p = line;
					p += wsprintfA(p, "code at rip    :");
					for (unsigned char b : bytes)
						p += wsprintfA(p, " %02X", b);
					wsprintfA(p, "\r\n");
					write_crash_line(file, line);
				}
				else
				{
					write_crash_line(file, "code at rip    : unreadable (rip itself is not mapped)\r\n");
				}

				write_crash_line(file, "stack          :\r\n");
				write_stack_walk(file, ctx);
			}

			CloseHandle(file);
		}

		LONG WINAPI on_unhandled_exception(EXCEPTION_POINTERS *info)
		{
			if (info == nullptr || info->ExceptionRecord == nullptr)
				return EXCEPTION_CONTINUE_SEARCH;

			// Re-entered: a filter we chained to has chained back to us. The report is written
			// already; stay out of the way and let the search go on.
			if (s_in_filter.exchange(true))
				return EXCEPTION_CONTINUE_SEARCH;

			write_report(info);

			// Then hand the exception to whoever held the filter before us - the game's own crash
			// reporter, ReShade's, a debugger helper. SetUnhandledExceptionFilter REPLACES rather
			// than chains, and returning CONTINUE_SEARCH does not call the predecessor, so until
			// P4-028 every filter this one displaced (rearm() displaces them on purpose) was cut out
			// of the crash. Never swallow the crash ourselves.
			const LPTOP_LEVEL_EXCEPTION_FILTER previous = s_previous_filter;
			const LONG verdict = (previous != nullptr && previous != on_unhandled_exception)
				? previous(info)
				: EXCEPTION_CONTINUE_SEARCH;

			s_in_filter.store(false);
			return verdict;
		}
	}

	void breadcrumb(const char *where)
	{
		t_breadcrumb = where;
		++t_breadcrumb_count;
	}

	void install()
	{
		s_previous_filter = SetUnhandledExceptionFilter(on_unhandled_exception);
	}

	void rearm()
	{
		// Runs from present, so this is off the loader lock and off any crash path.
		prepare_crash_path();

		LPTOP_LEVEL_EXCEPTION_FILTER previous = SetUnhandledExceptionFilter(on_unhandled_exception);

		// Remember whoever displaced us, so remove() still restores the right one. If we were
		// already the filter, previous is our own function and there is nothing to record.
		if (previous != nullptr && previous != on_unhandled_exception)
			s_previous_filter = previous;
	}

	void remove()
	{
		SetUnhandledExceptionFilter(s_previous_filter);
		s_previous_filter = nullptr;
	}
}
