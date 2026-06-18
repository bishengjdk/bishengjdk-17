/*
 * Copyright (c) 2020, Microsoft Corporation. All rights reserved.
 * DO NOT ALTER OR REMOVE COPYRIGHT NOTICES OR THIS FILE HEADER.
 *
 * This code is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 only, as
 * published by the Free Software Foundation.
 *
 * This code is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License
 * version 2 for more details (a copy is included in the LICENSE file that
 * accompanied this code).
 *
 * You should have received a copy of the GNU General Public License version
 * 2 along with this work; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA.
 *
 * Please contact Oracle, 500 Oracle Parkway, Redwood Shores, CA 94065 USA
 * or visit www.oracle.com if you need additional information or have any
 * questions.
 *
 */

#include "precompiled.hpp"
#include "runtime/arguments.hpp"
#include "runtime/frame.inline.hpp"
#include "runtime/globals.hpp"
#include "runtime/globals_extension.hpp"
#include "runtime/java.hpp"
#include "runtime/thread.inline.hpp"

#include <io.h>
#include <direct.h>
#include <process.h>

frame JavaThread::pd_last_frame() {
  assert(has_last_Java_frame(), "must have last_Java_sp() when suspended");
  vmassert(_anchor.last_Java_pc() != NULL, "not walkable");
  return frame(_anchor.last_Java_sp(), _anchor.last_Java_fp(), _anchor.last_Java_pc());
}

// For Forte Analyzer AsyncGetCallTrace profiling support - thread is
// currently interrupted by SIGPROF
bool JavaThread::pd_get_top_frame_for_signal_handler(frame* fr_addr,
  void* ucontext, bool isInJava) {

  assert(Thread::current() == this, "caller must be current thread");
  return pd_get_top_frame(fr_addr, ucontext, isInJava);
}

bool JavaThread::pd_get_top_frame_for_profiling(frame* fr_addr, void* ucontext, bool isInJava) {
  return pd_get_top_frame(fr_addr, ucontext, isInJava);
}

bool JavaThread::pd_get_top_frame(frame* fr_addr, void* ucontext, bool isInJava) {

  assert(this->is_Java_thread(), "must be JavaThread");

  JavaThread* jt = (JavaThread *)this;

  // If we have a last_Java_frame, then we should use it even if
  // isInJava == true.  It should be more reliable than CONTEXT info.
  if (jt->has_last_Java_frame() && jt->frame_anchor()->walkable()) {
    *fr_addr = jt->pd_last_frame();
    return true;
  }

  // At this point, we don't have a last_Java_frame, so
  // we try to glean some information out of the CONTEXT
  // if we were running Java code when SIGPROF came in.
  if (isInJava) {
    frame ret_frame = os::fetch_frame_from_context(ucontext);
    if (ret_frame.pc() == NULL || ret_frame.sp() == NULL ) {
      // CONTEXT wasn't useful
      return false;
    }

    if (!ret_frame.safe_for_sender(jt)) {
#if COMPILER2_OR_JVMCI
      // C2 and JVMCI use ebp as a general register see if NULL fp helps
      frame ret_frame2(ret_frame.sp(), NULL, ret_frame.pc());
      if (!ret_frame2.safe_for_sender(jt)) {
        // nothing else to try if the frame isn't good
        return false;
      }
      ret_frame = ret_frame2;
#else
      // nothing else to try if the frame isn't good
      return false;
#endif // COMPILER2_OR_JVMCI
    }
    *fr_addr = ret_frame;
    return true;
  }

  // nothing else to try
  return false;
}

void JavaThread::cache_global_variables() { }

static char* get_java_executable_path() {
  const char* java_home = Arguments::get_property("java.home");
  if (java_home != NULL) {
    char* path = NEW_C_HEAP_ARRAY(char, MAXPATHLEN, mtInternal);
    jio_snprintf(path, MAXPATHLEN, "%s/bin/java.exe", java_home);
    return path;
  }
  return os::strdup("java.exe");
}

static char* get_complete_classpath() {
  const char* env_cp = Arguments::get_property("env.class.path");
  if (env_cp == NULL || env_cp[0] == '\0') {
    env_cp = ::getenv("CLASSPATH");
  }
  return (char *)env_cp;
}

static bool can_read_classlist(const char* class_list_path) {
  HANDLE h = CreateFileA(class_list_path, GENERIC_READ | GENERIC_WRITE,
                         0, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) return false;
  OVERLAPPED ov = {0};
  bool locked = LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov);
  if (locked) {
    UnlockFileEx(h, 0, 1, 0, &ov);
  }
  CloseHandle(h);
  return locked;
}

static void construct_path(char *dest, size_t dest_size, const char *base, const char *suffix) {
  size_t base_len = strlen(base);
  size_t suffix_len = strlen(suffix);
  guarantee(base_len + suffix_len < dest_size, "base path too long!");
  jio_snprintf(dest, dest_size, "%s%s", base, suffix);
}

static void create_jsa(const char* class_list_path, const char* appcds_path, const JavaVMInitArgs* original_args) {
  const char* classpath = get_complete_classpath();
  if (classpath == NULL) {
    classpath = ".";
  }
  char* java_path = get_java_executable_path();
  int arg_count = Arguments::num_jvm_args();
  char** vm_args  = Arguments::jvm_args_array();

  int total_args = arg_count + 9;
  char** args = NEW_C_HEAP_ARRAY(char*, total_args + 1, mtInternal);
  int idx = 0;

  args[idx++] = java_path;
  args[idx++] = os::strdup("-Xshare:dump");
  args[idx++] = os::strdup("-XX:+UnlockDiagnosticVMOptions");
  args[idx++] = os::strdup("-XX:+SkipSharedClassPathCheck");

  char shared_class_list_file[PATH_MAX];
  construct_path(shared_class_list_file, sizeof(shared_class_list_file), "-XX:SharedClassListFile=", class_list_path);
  args[idx++] = os::strdup(shared_class_list_file);

  char shared_archive_file[PATH_MAX];
  construct_path(shared_archive_file, sizeof(shared_archive_file), "-XX:SharedArchiveFile=", appcds_path);
  args[idx++] = os::strdup(shared_archive_file);

  args[idx++] = os::strdup("-classpath");
  args[idx++] = os::strdup(classpath);
  for (int i = 0; i < arg_count; i++) {
    if (vm_args[i] != NULL && strstr(vm_args[i], "AutoSharedArchivePath") == NULL
                           && strstr(vm_args[i], "JProfilingCacheAutoArchiveDir") == NULL) {
      args[idx++] = os::strdup(vm_args[i]);
    }
  }
  args[idx++] = os::strdup("-version");
  args[idx] = NULL;

  if (PrintAutoAppCDS) {
    int i = 0;
    while (args[i] != NULL) {
      tty->print_cr("args[%d] = %s", i, args[i]);
      i++;
    }
  }

  // Build command line string
  char cmd_line[32768] = {0};
  for (int i = 0; args[i] != NULL; i++) {
    if (i > 0) strcat_s(cmd_line, sizeof(cmd_line), " ");
    strcat_s(cmd_line, sizeof(cmd_line), "\"");
    strcat_s(cmd_line, sizeof(cmd_line), args[i]);
    strcat_s(cmd_line, sizeof(cmd_line), "\"");
  }

  STARTUPINFOA si = {0};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi = {0};

  if (CreateProcessA(NULL, cmd_line, NULL, NULL, FALSE, CREATE_NEW_PROCESS_GROUP | DETACHED_PROCESS,
                     NULL, NULL, &si, &pi)) {
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
  }

  // Free allocated args
  for (int i = 1; args[i] != NULL; i++) {
    os::free(args[i]);
  }
  FREE_C_HEAP_ARRAY(char*, args);
}

void JavaThread::handle_appcds_for_executor(const JavaVMInitArgs* args) {
  if (FLAG_IS_DEFAULT(AutoSharedArchivePath)) {
    return;
  }

  if (AutoSharedArchivePath == NULL) {
    warning("AutoSharedArchivePath should not be empty. Please set the specific path.");
    return;
  }

  static char base_path[JVM_MAXPATHLEN] = {'\0'};
  jio_snprintf(base_path, sizeof(base_path), "%s", AutoSharedArchivePath);

  DWORD attr = GetFileAttributesA(base_path);
  if (attr == INVALID_FILE_ATTRIBUTES) {
    if (_mkdir(base_path) != 0) {
      vm_exit_during_initialization(err_msg("can't create dirs %s", base_path));
    }
  }

  char class_list_path[PATH_MAX];
  char appcds_path[PATH_MAX];
#if INCLUDE_AGGRESSIVE_CDS
  char aggrecds_path[PATH_MAX];
#endif

  construct_path(class_list_path, sizeof(class_list_path), base_path, "\\appcds.lst");
  construct_path(appcds_path, sizeof(appcds_path), base_path, "\\appcds.jsa");
#if INCLUDE_AGGRESSIVE_CDS
  construct_path(aggrecds_path, sizeof(aggrecds_path), base_path, "\\aggrecds.jsa");
#endif

  if (PrintAutoAppCDS) {
    tty->print_cr("classlist file : %s", class_list_path);
    tty->print_cr("appcds jsa file : %s", appcds_path);
#if INCLUDE_AGGRESSIVE_CDS
    if (UseAggressiveCDS) {
      tty->print_cr("aggressive jsa file : %s", aggrecds_path);
    }
#endif
  }

  const char* class_list_ptr = class_list_path;
  const char* appcds_ptr = appcds_path;
#if INCLUDE_AGGRESSIVE_CDS
  const char* aggrecds_ptr = aggrecds_path;

  if (UseAggressiveCDS) {
    if (GetFileAttributesA(aggrecds_path) != INVALID_FILE_ATTRIBUTES) {
      if (PrintAutoAppCDS) {
        tty->print_cr("Use Aggressive JSA.\n");
      }
      UnlockDiagnosticVMOptions = true;
      UnlockExperimentalVMOptions = true;
      SkipSharedClassPathCheck = true;
      UseSharedSpaces = true;
      RequireSharedSpaces = true;
      JVMFlagAccess::set_ccstr(JVMFlag::find_declared_flag((char*)"SharedArchiveFile"), &aggrecds_ptr, JVMFlagOrigin::COMMAND_LINE);
      return;
    }
  }
#endif

  if (GetFileAttributesA(appcds_path) != INVALID_FILE_ATTRIBUTES) {
#if INCLUDE_AGGRESSIVE_CDS
    if (UseAggressiveCDS) {
      if (PrintAutoAppCDS) {
        tty->print_cr("Generate Aggressive JSA.\n");
      }
    }
#endif
    UnlockDiagnosticVMOptions = true;
    UnlockExperimentalVMOptions = true;
    SkipSharedClassPathCheck = true;
    UseSharedSpaces = true;
    RequireSharedSpaces = true;
    JVMFlagAccess::set_ccstr(JVMFlag::find_declared_flag((char*)"SharedArchiveFile"), &appcds_ptr, JVMFlagOrigin::COMMAND_LINE);
#if INCLUDE_AGGRESSIVE_CDS
    if (UseAggressiveCDS) {
      DynamicDumpSharedSpaces = true;
      JVMFlagAccess::set_ccstr(JVMFlag::find_declared_flag((char*)"ArchiveClassesAtExit"), &aggrecds_ptr, JVMFlagOrigin::COMMAND_LINE);
    }
#endif
    return;
  }

  if (GetFileAttributesA(class_list_path) != INVALID_FILE_ATTRIBUTES) {
    if (!can_read_classlist(class_list_path)) {
      if (PrintAutoAppCDS) {
        tty->print_cr("classlist is generating, can't create jsa by %d now.", os::current_process_id());
      }
      return;
    }
    if (GetFileAttributesA(appcds_path) == INVALID_FILE_ATTRIBUTES) {
      if (PrintAutoAppCDS) {
        tty->print_cr("generate JSA file by %d.", os::current_process_id());
      }
      create_jsa(class_list_path, appcds_path, args);
    }
  } else {
    if (!can_read_classlist(class_list_path)) {
      return;
    }
    if (PrintAutoAppCDS) {
      tty->print_cr("generate classlist file by %d.", os::current_process_id());
    }
    if (NUMANodesRandom != 0) {
      NUMANodesRandom = 0;
    }
    UseSharedSpaces = false;
    RequireSharedSpaces = false;
    JVMFlagAccess::set_ccstr(JVMFlag::find_declared_flag((char*)"DumpLoadedClassList"), &class_list_ptr, JVMFlagOrigin::COMMAND_LINE);
  }
}
