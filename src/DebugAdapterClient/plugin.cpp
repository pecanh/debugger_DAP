/*
 * This file is part of the Code::Blocks IDE and licensed under the GNU General Public License, version 3
 * http://www.gnu.org/licenses/gpl-3.0.html
 *
*/

// System include files
//#include <algorithm>
#include <tinyxml2.h>

#include <wx/app.h>
#include <wx/event.h>
#include <wx/xrc/xmlres.h>
#include <wx/wxscintilla.h>
#include <wx/socket.h>  //(ph 2024/05/08) Find available socket port
#include <wx/utils.h>   //(ph 2024/08/24) FindWindowbyName()
#include <wx/stattext.h> //(ph 2024/10/15)
#include <wx/tokenzr.h>  // (ph 26/10/19)

#ifndef __WX_MSW__
    #include <dirent.h>
    #include <stdlib.h>
#endif
#ifdef __MINGW64__
    #include <debugapi.h>
#endif // __MINGW64__

// CB include files (not DAP)
//#include "sdk.h"
#include "cbdebugger_interfaces.h"
#include "cbproject.h"
#include "compilercommandgenerator.h"
#include "compilerfactory.h"
#include "configurationpanel.h"
#include "configmanager.h"
//#include "infowindow.h" included by plugin.h in DAP_Watches.h
#include "macrosmanager.h"
#include "manager.h"
//#include "pipedprocess.h"
#include "projectmanager.h"
#include "editormanager.h" //(ph 2024/09/02)
#include "cbeditor.h"
#include "cbstyledtextctrl.h"

// DAP debugger includes
#include "dlg_ProjectOptions.h"
#include "dlg_SettingsOptions.h"
//#include "dlg_WatchEdit.h"
#include "debugger_logger.h"
#include "plugin.h"
#include "DAP_Debugger_State.h"
#include "DAP_Breakpoints.h"

// DAP protocol includes
#include "dap.hpp"

// Other includes
#include "helpers.h"

// ----------------------------------------------------------------------------
namespace
// ----------------------------------------------------------------------------
{
    //XML file root tag for data
    static const char* XML_CFG_ROOT_TAG = "Debugger_layout_file";

    int const id_gdb_poll_timer = wxNewId();

    // Register the plugin with Code::Blocks.
    // We are using an anonymous namespace so we don't litter the global one.
    // this auto-registers the plugin
    PluginRegistrant<Debugger_DAP> reg("debugger_dap");

    // ----------------------------------------------------------------------------
    wxString GetLibraryPath(const wxString & oldLibPath, Compiler * compiler, ProjectBuildTarget * target, cbProject * project)
    // ----------------------------------------------------------------------------
    {
        if (compiler && target)
        {
            wxString newLibPath;
            const wxString libPathSep = platform::windows ? ";" : ":";
            newLibPath << "." << libPathSep;
            CompilerCommandGenerator * generator = compiler->GetCommandGenerator(project);
            newLibPath << GetStringFromArray(generator->GetLinkerSearchDirs(target), libPathSep);
            delete generator;

            if (newLibPath.Mid(newLibPath.Length() - 1, 1) != libPathSep)
            {
                newLibPath << libPathSep;
            }

            newLibPath << oldLibPath;
            return newLibPath;
        }
        else
        {
            return oldLibPath;
        }
    }

    [[maybe_unused]] bool wxFound(int result){return result != wxNOT_FOUND;};

    wxString m_Version = VERSION;


} // anonymous namespace

// ----------------------------------------------------------------------------
// events handling
// ----------------------------------------------------------------------------
BEGIN_EVENT_TABLE(Debugger_DAP, cbDebuggerPlugin)
    EVT_IDLE(Debugger_DAP::OnIdle)
    EVT_TIMER(id_gdb_poll_timer, Debugger_DAP::OnTimer)

END_EVENT_TABLE()

// constructor
// ----------------------------------------------------------------------------
Debugger_DAP::Debugger_DAP()
// ----------------------------------------------------------------------------
    : cbDebuggerPlugin("DAP", "debugger_dap"),
      m_pProject(nullptr),
      m_dapPid(0),
      m_pid_attached(0),
      m_steppingIntoInstruction(false)
{
    if (!Manager::LoadResource("debugger_dap.zip"))
    {
        NotifyMissingFile("debugger_dap.zip");
    }

    m_pTerminalMgr = nullptr;
    //-Debugger_State::AddState(Debugger_State::eDAPState::NotConnected); //(ph 2024/06/06)
    Debugger_State::RemoveState(Debugger_State::eDAPState::Connected); //(ph 2024/06/06)
    m_pLogger = new dbg_DAP::LogPaneLogger(this);
    // bind the client events
    m_dapClient.Bind(wxEVT_DAP_STOPPED_EVENT,                   &Debugger_DAP::OnStopped,               this);
    m_dapClient.Bind(wxEVT_DAP_INITIALIZED_EVENT,               &Debugger_DAP::OnInitializedEvent,      this);
    m_dapClient.Bind(wxEVT_DAP_INITIALIZE_RESPONSE,             &Debugger_DAP::OnInitializeResponse,    this);
    m_dapClient.Bind(wxEVT_DAP_EXITED_EVENT,                    &Debugger_DAP::OnExited,                this);
    m_dapClient.Bind(wxEVT_DAP_TERMINATED_EVENT,                &Debugger_DAP::OnTerminated,            this);
    m_dapClient.Bind(wxEVT_DAP_STACKTRACE_RESPONSE,             &Debugger_DAP::OnStackTrace,            this);
    m_dapClient.Bind(wxEVT_DAP_SCOPES_RESPONSE,                 &Debugger_DAP::OnScopes,                this);
    m_dapClient.Bind(wxEVT_DAP_VARIABLES_RESPONSE,              &Debugger_DAP::OnVariables,             this);
    m_dapClient.Bind(wxEVT_DAP_OUTPUT_EVENT,                    &Debugger_DAP::OnOutput,                this);
    m_dapClient.Bind(wxEVT_DAP_BREAKPOINT_LOCATIONS_RESPONSE,   &Debugger_DAP::OnBreakpointLocations,   this);
    m_dapClient.Bind(wxEVT_DAP_LOST_CONNECTION,                 &Debugger_DAP::OnConnectionError,       this);
    m_dapClient.Bind(wxEVT_DAP_SET_SOURCE_BREAKPOINT_RESPONSE,  &Debugger_DAP::OnBreakpointDataSet,     this);
    m_dapClient.Bind(wxEVT_DAP_SET_FUNCTION_BREAKPOINT_RESPONSE,&Debugger_DAP::OnBreakpointFunctionSet, this);
    m_dapClient.Bind(wxEVT_DAP_LAUNCH_RESPONSE,                 &Debugger_DAP::OnLaunchResponse,        this);
    m_dapClient.Bind(wxEVT_DAP_RUN_IN_TERMINAL_REQUEST,         &Debugger_DAP::OnRunInTerminalRequest,  this);
    m_dapClient.Bind(wxEVT_DAP_LOG_EVENT,                       &Debugger_DAP::OnDapLog,                this);
    m_dapClient.Bind(wxEVT_DAP_MODULE_EVENT,                    &Debugger_DAP::OnDapModuleEvent,        this);
    m_dapClient.Bind(wxEVT_DAP_CONFIGURARIONE_DONE_RESPONSE,    &Debugger_DAP::OnConfigurationDoneResponse, this);
    m_dapClient.Bind(wxEVT_DAP_THREADS_RESPONSE,                &Debugger_DAP::OnThreadsResponse,       this);
    m_dapClient.Bind(wxEVT_DAP_STOPPED_ON_ENTRY_EVENT,          &Debugger_DAP::OnStopOnEntryEvent,      this);
    m_dapClient.Bind(wxEVT_DAP_PROCESS_EVENT,                   &Debugger_DAP::OnProcessEvent,          this);
    m_dapClient.Bind(wxEVT_DAP_BREAKPOINT_EVENT,                &Debugger_DAP::OnBreakpointEvent,       this);
    m_dapClient.Bind(wxEVT_DAP_CONTINUED_EVENT,                 &Debugger_DAP::OnContinuedEvent,        this);
    m_dapClient.Bind(wxEVT_DAP_DEBUGPYWAITINGFORSERVER_EVENT,   &Debugger_DAP::OnDebugPYWaitingForServerEvent, this);
    m_dapClient.Bind(wxEVT_DAP_DISASSEMBLE_RESPONSE,            &Debugger_DAP::OnDisassembleResponse,   this);  //(ph 2024/08/26)
    m_dapClient.Bind(wxEVT_DAP_READ_MEMORY_RESPONSE,            &Debugger_DAP::OnReadMemoryResponse,    this);
    m_dapClient.Bind(wxEVT_DAP_GOTO_RESPONSE,                   &Debugger_DAP::OnGotoResponse,          this);  //(ph 2024/11/08)
    m_dapClient.Bind(wxEVT_DAP_GOTOTARGETS_RESPONSE,            &Debugger_DAP::OnGotoTargetsResponse,   this);  //(ph 2024/11/12)
    m_dapClient.Bind(wxEVT_DAP_ATTACH_RESPONSE_EVENT,           &Debugger_DAP::OnAttachToProcessResponse,this);  // (ph 25/10/01)

    m_dapClient.SetWantsLogEvents(true); // send use log events
    pDAPBreakpoints =   new DBG_DAP_Breakpoints(this, m_pLogger, &m_dapClient);
    pDAPCallStack =     new DBG_DAP_CallStack(this, m_pLogger, &m_dapClient);
    pDAPWatches =       new DBG_DAP_Watches(this, m_pLogger, &m_dapClient);
    //(ph 2024/08/12)
    //wxString disasmFlavour = GetActiveConfigEx().GetDisassemblyFlavorCommand();
    //wxString disasmFlavour = wxString();
    // Initialize the DAPRegisters dialog pointer
    if (pDAPWatches)
        pDAPRegisters = pDAPWatches->GetInfoRegisters();
    if (pDAPWatches and pDAPCallStack)
        pDAPWatches->SetDAPCallStack(pDAPCallStack);
}

// destructor
// ----------------------------------------------------------------------------
Debugger_DAP::~Debugger_DAP() //dtor
// ----------------------------------------------------------------------------
{
    // unbind the client events
    m_dapClient.Unbind(wxEVT_DAP_STOPPED_EVENT,                   &Debugger_DAP::OnStopped,                 this);
    m_dapClient.Unbind(wxEVT_DAP_INITIALIZED_EVENT,               &Debugger_DAP::OnInitializedEvent,        this);
    m_dapClient.Unbind(wxEVT_DAP_INITIALIZE_RESPONSE,             &Debugger_DAP::OnInitializeResponse,      this);
    m_dapClient.Unbind(wxEVT_DAP_EXITED_EVENT,                    &Debugger_DAP::OnExited,                  this);
    m_dapClient.Unbind(wxEVT_DAP_TERMINATED_EVENT,                &Debugger_DAP::OnTerminated,              this);
    m_dapClient.Unbind(wxEVT_DAP_STACKTRACE_RESPONSE,             &Debugger_DAP::OnStackTrace,              this);
    m_dapClient.Unbind(wxEVT_DAP_SCOPES_RESPONSE,                 &Debugger_DAP::OnScopes,                  this);
    m_dapClient.Unbind(wxEVT_DAP_VARIABLES_RESPONSE,              &Debugger_DAP::OnVariables,               this);
    m_dapClient.Unbind(wxEVT_DAP_OUTPUT_EVENT,                    &Debugger_DAP::OnOutput,                  this);
    m_dapClient.Unbind(wxEVT_DAP_BREAKPOINT_LOCATIONS_RESPONSE,   &Debugger_DAP::OnBreakpointLocations,     this);
    m_dapClient.Unbind(wxEVT_DAP_LOST_CONNECTION,                 &Debugger_DAP::OnConnectionError,         this);
    m_dapClient.Unbind(wxEVT_DAP_SET_SOURCE_BREAKPOINT_RESPONSE,  &Debugger_DAP::OnBreakpointDataSet,       this);
    m_dapClient.Unbind(wxEVT_DAP_SET_FUNCTION_BREAKPOINT_RESPONSE,&Debugger_DAP::OnBreakpointFunctionSet,   this);
    m_dapClient.Unbind(wxEVT_DAP_LAUNCH_RESPONSE,                 &Debugger_DAP::OnLaunchResponse,          this);
    m_dapClient.Unbind(wxEVT_DAP_RUN_IN_TERMINAL_REQUEST,         &Debugger_DAP::OnRunInTerminalRequest,    this);
    m_dapClient.Unbind(wxEVT_DAP_LOG_EVENT,                       &Debugger_DAP::OnDapLog,                  this);
    m_dapClient.Unbind(wxEVT_DAP_MODULE_EVENT,                    &Debugger_DAP::OnDapModuleEvent,          this);
    m_dapClient.Unbind(wxEVT_DAP_CONFIGURARIONE_DONE_RESPONSE,    &Debugger_DAP::OnConfigurationDoneResponse,this);
    m_dapClient.Unbind(wxEVT_DAP_THREADS_RESPONSE,                &Debugger_DAP::OnThreadsResponse,          this);
    m_dapClient.Unbind(wxEVT_DAP_STOPPED_ON_ENTRY_EVENT,          &Debugger_DAP::OnStopOnEntryEvent,         this);
    m_dapClient.Unbind(wxEVT_DAP_PROCESS_EVENT,                   &Debugger_DAP::OnProcessEvent,             this);
    m_dapClient.Unbind(wxEVT_DAP_BREAKPOINT_EVENT,                &Debugger_DAP::OnBreakpointEvent,          this);
    m_dapClient.Unbind(wxEVT_DAP_CONTINUED_EVENT,                 &Debugger_DAP::OnContinuedEvent,           this);
    m_dapClient.Unbind(wxEVT_DAP_DEBUGPYWAITINGFORSERVER_EVENT,   &Debugger_DAP::OnDebugPYWaitingForServerEvent,  this);
    m_dapClient.Unbind(wxEVT_DAP_DISASSEMBLE_RESPONSE,            &Debugger_DAP::OnDisassembleResponse,      this); //(ph 2024/08/26)
    m_dapClient.Unbind(wxEVT_DAP_READ_MEMORY_RESPONSE,            &Debugger_DAP::OnReadMemoryResponse,       this);
    m_dapClient.Unbind(wxEVT_DAP_GOTO_RESPONSE,                   &Debugger_DAP::OnGotoResponse,             this); //(ph 2024/11/08)
    m_dapClient.Unbind(wxEVT_DAP_GOTOTARGETS_RESPONSE,            &Debugger_DAP::OnGotoTargetsResponse,      this); //(ph 2024/11/12)

    if (m_dapPid != 0)
    {
        wxKill(m_dapPid, wxSIGKILL, NULL, wxKILL_CHILDREN);
        m_dapPid = 0;
    }
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnAttachReal()
// ----------------------------------------------------------------------------
{
    m_appShutDown = false; //(ph 2025/01/24)

    Manager::Get()->GetLogManager()->DebugLog(wxString::Format("%s %d", __PRETTY_FUNCTION__, __LINE__));

    // Set current plugin version
    PluginInfo* pInfo = (PluginInfo*)(Manager::Get()->GetPluginManager()->GetPluginInfo(this));
    pInfo->version = m_Version;

    m_timer_poll_debugger.SetOwner(this, id_gdb_poll_timer);
    pDAPBreakpoints->OnAttachReal();
    // Do not use cbEVT_PROJECT_OPEN as the project may not be active!!!!
    Manager::Get()->RegisterEventSink(cbEVT_PROJECT_ACTIVATE,  new cbEventFunctor<Debugger_DAP, CodeBlocksEvent>(this, &Debugger_DAP::OnProjectOpened));
    Manager::Get()->RegisterEventSink(cbEVT_EDITOR_OPEN,  new cbEventFunctor<Debugger_DAP, CodeBlocksEvent>(this, &Debugger_DAP::OnEditorOpened)); //(ph 2024/11/06)
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnReleaseReal(bool appShutDown)
// ----------------------------------------------------------------------------
{
    if (appShutDown) m_appShutDown = true;
    // Do not log anything as we are closing
    DAPDebuggerResetData(dbg_DAP::ResetDataType::ResetData_All);
    pDAPBreakpoints->OnReleaseReal(appShutDown);

    if (m_pTerminalMgr) //remove the Shell Terminals Notebook from its dockable window and delete it
    {
        CodeBlocksDockEvent evt(cbEVT_REMOVE_DOCK_WINDOW);
        evt.pWindow = m_pTerminalMgr;
        Manager::Get()->ProcessEvent(evt);
        m_pTerminalMgr->Destroy();
        m_pTerminalMgr = nullptr;
    }
}

// ----------------------------------------------------------------------------
void Debugger_DAP::GetCurrentPosition(wxString& filename, int& line)
// ----------------------------------------------------------------------------
{
    // Get Filename and line from the current or chosen stack frame.

    //-Done- m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Functionality supported"), dbg_DAP::LogPaneLogger::LineType::Error);

    filename = wxString(); line = wxNOT_FOUND;
    if ((not Debugger_State::IsRunning()) or (not Debugger_State::IsStopped()) ) //(ph 2024/11/06)
        return;

    int activeStackFrame = pDAPCallStack->GetActiveStackFrame();
    if (activeStackFrame < 0) return; //(ph 2025/01/26)

    cbStackFrame::ConstPointer pStackFrame = pDAPCallStack->GetStackFrame(activeStackFrame);
    const dbg_DAP::cbStackFrameXtn* pXtn = static_cast<const dbg_DAP::cbStackFrameXtn*>(pStackFrame.get());
    if (not pXtn) return;
    filename = pXtn->GetFilename();
    wxString lineStr = pXtn->GetLine();
    if (lineStr.Length()) line = std::atoi(lineStr);
    return;
}

// ----------------------------------------------------------------------------
bool Debugger_DAP::SupportsFeature(cbDebuggerFeature::Flags flag)
// ----------------------------------------------------------------------------
{
    switch (flag)
    {
        case cbDebuggerFeature::Breakpoints:
        case cbDebuggerFeature::Callstack:
        case cbDebuggerFeature::Watches:
        case cbDebuggerFeature::ValueTooltips:
        case cbDebuggerFeature::RunToCursor:
        case cbDebuggerFeature::Threads: //(ph 2024/06/13)
        case cbDebuggerFeature::SetNextStatement:
        case cbDebuggerFeature::CPURegisters:
        case cbDebuggerFeature::Disassembly:
        case cbDebuggerFeature::ExamineMemory: //(ph 2024/10/05)

        return true;


        default:
            return false;
    }
}

// ----------------------------------------------------------------------------
cbDebuggerConfiguration * Debugger_DAP::LoadConfig(const ConfigManagerWrapper & config)
// ----------------------------------------------------------------------------
{
    return new dbg_DAP::DebuggerConfiguration(config);
}

// ----------------------------------------------------------------------------
dbg_DAP::DebuggerConfiguration& Debugger_DAP::GetActiveConfigEx()
// ----------------------------------------------------------------------------
{
    return static_cast<dbg_DAP::DebuggerConfiguration&>(GetActiveConfig());
}

// ----------------------------------------------------------------------------
cbConfigurationPanel * Debugger_DAP::GetProjectConfigurationPanel(wxWindow* parent, cbProject* project)
// ----------------------------------------------------------------------------
{
    dbg_DAP::DebuggerOptionsProjectDlg * dlg = new dbg_DAP::DebuggerOptionsProjectDlg(parent, this, project);
    return dlg;
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnIdle(wxIdleEvent& event)
// ----------------------------------------------------------------------------
{
    event.Skip();
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnTimer(wxTimerEvent& /*event*/)
// ----------------------------------------------------------------------------
{
    wxWakeUpIdle();
}

// ----------------------------------------------------------------------------
void Debugger_DAP::UpdateDebugDialogs(bool bClearAllData)
// ----------------------------------------------------------------------------
{
    pDAPBreakpoints->UpdateDebugDialogs(bClearAllData);
    pDAPCallStack->UpdateDebugDialogs(bClearAllData);
    pDAPWatches->UpdateDebugDialogs(bClearAllData);

    if (bClearAllData)
    {
        cbCPURegistersDlg* pDialogCPURegisters = Manager::Get()->GetDebuggerManager()->GetCPURegistersDialog();

        if (pDialogCPURegisters)
        {
            pDialogCPURegisters->Clear();
        }

        cbDisassemblyDlg * pDialogDisassembly = Manager::Get()->GetDebuggerManager()->GetDisassemblyDialog();

        if (pDialogDisassembly)
        {
            cbStackFrame sf;
            pDialogDisassembly->Clear(sf);
        }

        //(ph 2024/10/05)
        cbExamineMemoryDlg* pDialogExamineMemory = Manager::Get()->GetDebuggerManager()->GetExamineMemoryDialog();
        if (pDialogExamineMemory)
        {
            pDialogExamineMemory->SetBaseAddress("");
            pDialogExamineMemory->Clear();
        }

    }
}

// ----------------------------------------------------------------------------
bool Debugger_DAP::Debug(bool breakOnEntry)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("starting debugger"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    StartType start_type = breakOnEntry ? StartTypeStepInto : StartTypeRun;
    pDAPBreakpoints->m_start_type = start_type; //(ph 2024/06/07)
    return (not EnsureBuildUpToDate(start_type) );
}

// ----------------------------------------------------------------------------
bool Debugger_DAP::SelectCompiler(cbProject & project, Compiler *& compiler,
                                  ProjectBuildTarget*& target, long pid_to_attach)
// ----------------------------------------------------------------------------
{
    // select the build target to debug
    target = NULL;
    compiler = NULL;
    wxString active_build_target = wxString(); //(ph 2025/01/23)

    //-wxString active_build_target = project.GetActiveBuildTarget();
    if (pid_to_attach == 0)          //(ph 2025/01/22)
        active_build_target = project.GetActiveBuildTarget();

    if (pid_to_attach == 0)
    {
        if (!project.BuildTargetValid(active_build_target, false))
        {
            int tgtIdx = project.SelectTarget();

            if (tgtIdx == -1)
            {
                m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Selecting target cancelled"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
                return false;
            }

            target = project.GetBuildTarget(tgtIdx);
            active_build_target = target->GetTitle();
        }
        else
        {
            target = project.GetBuildTarget(active_build_target);
        }

        // make sure it's not a commands-only target
        if (target->GetTargetType() == ttCommandsOnly)
        {
            cbMessageBox(_("The selected target is only running pre/post build step commands\n"
                           "Can't debug such a target..."), _("Information"), wxICON_INFORMATION);
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("The selected target is only running pre/post build step commands,Can't debug such a target... ")), dbg_DAP::LogPaneLogger::LineType::Error);
            return false;
        }

        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("Selecting target: %s"), target->GetTitle()), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
        // find the target's compiler (to see which debugger to use)
        compiler = CompilerFactory::GetCompiler(target ? target->GetCompilerID() : project.GetCompilerID());
    }
    else
    {
        compiler = CompilerFactory::GetDefaultCompiler();
    }

    return true;
}

// ----------------------------------------------------------------------------
bool Debugger_DAP::CompilerFinished(bool compilerFailed, StartType startType)
// ----------------------------------------------------------------------------
{
    pDAPBreakpoints->CompilerFinished(compilerFailed, startType);

    if (!compilerFailed && (startType != StartTypeUnknown))
    {
        ProjectManager & project_manager = *Manager::Get()->GetProjectManager();
        cbProject * project = project_manager.GetActiveProject();

        if (project)
        {
            return StartDebugger(project, startType) == 0;
        }
        else
        {
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Cannot debug as no active project"), dbg_DAP::LogPaneLogger::LineType::Error);
        }
    }

    return false;
}

// "===================================================================================="
// "  ____    ____     ___        _   _____    ____   _____       ___      __  _____    "
// " |  _ \  |  _ \   / _ \      | | | ____|  / ___| |_   _|     |_ _|    / / |  ___|   "
// " | |_) | | |_) | | | | |  _  | | |  _|   | |       | |        | |    / /  | |_      "
// " |  __/  |  _ <  | |_| | | |_| | | |___  | |___    | |        | |   / /   |  _|     "
// " |_|     |_| \_\  \___/   \___/  |_____|  \____|   |_|       |___| /_/    |_|       "
// "                                                                                    "
// "===================================================================================="

// ----------------------------------------------------------------------------
void Debugger_DAP::OnProjectOpened(CodeBlocksEvent & event)
// ----------------------------------------------------------------------------
{
    // allow others to catch this
    event.Skip();

    if (GetActiveConfigEx().GetFlag(dbg_DAP::DebuggerConfiguration::PersistDebugElements))
    {
        LoadStateFromFile(event.GetProject());
    }

    // This allows the RuntoCursor/StepInto/ and Run menu/buttons to be enabled.
    Debugger_State::AddState(Debugger_State::eDAPState::Stopped); //(ph 2024/06/05)
}

// ----------------------------------------------------------------------------
void Debugger_DAP::CleanupWhenProjectClosed(cbProject * project)
// ----------------------------------------------------------------------------
{
    if (GetActiveConfigEx().GetFlag(dbg_DAP::DebuggerConfiguration::PersistDebugElements))
    {
        SaveStateToFile(project);
    }

    pDAPBreakpoints->CleanupWhenProjectClosed(project);
    pDAPCallStack->CleanupWhenProjectClosed(project);
    pDAPWatches->CleanupWhenProjectClosed(project);

    if (!project)
    {
        UpdateDebugDialogs(true);
    }

    ClearLog();

    if (m_pTerminalMgr) //remove the Shell Terminals Notebook from its dockable window and delete it
    {
        CodeBlocksDockEvent evt(cbEVT_REMOVE_DOCK_WINDOW);
        evt.pWindow = m_pTerminalMgr;
        Manager::Get()->ProcessEvent(evt);
        m_pTerminalMgr->Destroy();
        m_pTerminalMgr = nullptr;
    }
}

// "========================================================================================================="
// "  _          _      _   _   _   _    ____   _   _        __    ____    _____      _      ____    _____   "
// " | |        / \    | | | | | \ | |  / ___| | | | |      / /   / ___|  |_   _|    / \    |  _ \  |_   _|  "
// " | |       / _ \   | | | | |  \| | | |     | |_| |     / /    \___ \    | |     / _ \   | |_) |   | |    "
// " | |___   / ___ \  | |_| | | |\  | | |___  |  _  |    / /      ___) |   | |    / ___ \  |  _ <    | |    "
// " |_____| /_/   \_\  \___/  |_| \_|  \____| |_| |_|   /_/      |____/    |_|   /_/   \_\ |_| \_\   |_|    "
// "                                                                                                         "
// "========================================================================================================="

// ----------------------------------------------------------------------------
int Debugger_DAP::StartDebugger(cbProject* project, StartType start_type)
// ----------------------------------------------------------------------------
{
    Compiler * compiler;
    ProjectBuildTarget * target;
    //-SelectCompiler(*project, compiler, target, 0);
    SelectCompiler(*project, compiler, target, m_pid_attached); //(ph 2025/01/23)

    if (!compiler)
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Cannot debug as no compiler found!"), dbg_DAP::LogPaneLogger::LineType::Error);
        return 2;
    }

    if (!target and (m_pid_attached == 0))
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Cannot debug as no target found!"), dbg_DAP::LogPaneLogger::LineType::Error);
        return 3;
    }

    // is debugger accessible, i.e. can we find it?
    wxString dap_debugger = GetActiveConfigEx().GetDAP_Executable(true);

    if (!wxFileExists(dap_debugger))
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("Cannot find dap_debugger. Currently set to: %s"), dap_debugger), dbg_DAP::LogPaneLogger::LineType::Error);
        return 4;
    }

    // Debugger must be a lldb type debugger
    wxFileName fnDebugger(dap_debugger);
    if (not fnDebugger.GetFullName().Lower().Contains("lldb"))
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("Cannot find lldb dap type debugger. Currently set to: %s"), dap_debugger), dbg_DAP::LogPaneLogger::LineType::Error);
    }

    wxString dap_port_number = GetActiveConfigEx().GetDAP_PortNumber();

    // If no DAP port is configured, ask the user if they want to find an available one.
    if (dap_port_number.IsEmpty())
    {
        if (cbMessageBox(_("No DAP port number is set in the project configuration.\nShould I try to find an available port?"), _("DAP Debugger"), wxYES_NO | wxICON_QUESTION) == wxID_YES)
        {
            // Attempt to find an available socket port.
            int intResult = dbg_DAP::Find_available_port();
            if (intResult > 0)
            {
                // Found a port, update the local variable and persist it to the configuration.
                dap_port_number = wxString::Format("%d", intResult);
                GetActiveConfigEx().SetDAP_PortNumber(dap_port_number);
            }
            else
            {
                m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Cannot obtain socket port number!"), dbg_DAP::LogPaneLogger::LineType::Error);
                return 6;
            }
        }
        else
        {
            // User declined to find a port, so we cannot start the debugger.
            return 7;
        }
    }

    wxString debuggee, working_dir;

    if ((m_pid_attached == 0) and (not GetDebuggee(debuggee, working_dir, target)) ) //(ph 2025/01/23)
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Cannot find debuggee!"), dbg_DAP::LogPaneLogger::LineType::Error);
        return 6;
    }
    wxFileName fnPaths = debuggee; //(ph 2024/06/09) remove dots
    fnPaths.Normalize(wxPATH_NORM_DOTS | wxPATH_NORM_ABSOLUTE);
    debuggee = fnPaths.GetFullPath();
    fnPaths = working_dir;
    fnPaths.Normalize(wxPATH_NORM_DOTS | wxPATH_NORM_ABSOLUTE);
    working_dir = fnPaths.GetPath();
    fnPaths = dap_debugger;
    fnPaths.Normalize(wxPATH_NORM_DOTS | wxPATH_NORM_ABSOLUTE);
    dap_debugger = fnPaths.GetFullPath();
    wxString msg = wxString::Format("debugee: %s\nworking_dir: %s\ndap_debugger: %s", debuggee, working_dir, dap_debugger);
    msg.Prepend("StartDebugger()/debuggee/workingDir");
    Manager::Get()->GetLogManager()->DebugLog(msg);

    bool bConsole = m_pid_attached ? false : target->GetTargetType() == ttConsoleOnly; //(ph 2025/01/23)
    // ---------------------------------------------------------------------------------------------------------------------
    int res = LaunchDebugger(project, dap_debugger, debuggee, dap_port_number, working_dir, 0, bConsole, start_type);
    // ---------------------------------------------------------------------------------------------------------------------

    if (res != 0)
    {
        return res;
    }

    #ifndef __WXMSW__ ///Linux
    // Windows spawns a command window and as such does not require the terminal manager
    if (bConsole && (not m_pTerminalMgr))
    {
        m_pTerminalMgr = new DAPTerminalManager(Manager::Get()->GetAppWindow(), wxID_ANY, _("DAP Terminal I/O"));
        CodeBlocksDockEvent evt(cbEVT_ADD_DOCK_WINDOW);
        evt.name = _T("DAPWindow");
        evt.title = _("DAP Terminal Display");
        evt.pWindow = m_pTerminalMgr;
        evt.dockSide = CodeBlocksDockEvent::dsFloating;
        evt.shown = true; // CodeBlocksDockEvent defaults to hidden //Markovic
        evt.desiredSize.Set(400, 300);
        evt.floatingSize.Set(400, 300);
        evt.minimumSize.Set(200, 150);
        evt.stretch = true;
        Manager::Get()->ProcessEvent(evt); // Markovic
    }
    else if (bConsole && m_pTerminalMgr)    //Markovic
    {
        // Reuse the terminal from a previous session (it used to be destroyed
        // here, so the 2nd debug run had no output window).
        m_pTerminalMgr->AppendString("\n--- new debug session ---\n");
        CodeBlocksDockEvent evt(cbEVT_SHOW_DOCK_WINDOW);
        evt.pWindow = m_pTerminalMgr;
        Manager::Get()->ProcessEvent(evt);
    }
    else
    {
        if (m_pTerminalMgr) //remove the Shell Terminals Notebook from its dockable window and delete it
        {
            CodeBlocksDockEvent evt(cbEVT_REMOVE_DOCK_WINDOW);
            evt.pWindow = m_pTerminalMgr;
            Manager::Get()->ProcessEvent(evt);

            m_pTerminalMgr->Destroy();
            m_pTerminalMgr = nullptr;
        }
    }
    #endif //__WXMSW__ // End Linux

    pDAPBreakpoints->SetDebuggee(debuggee);
    m_pProject = project;
    pDAPBreakpoints->SetProject(project);
    pDAPWatches->SetProject(project);
    // Load and Set any user saved watches
    pDAPWatches->LoadStateFromFile(project);
    return 0;
}

// ----------------------------------------------------------------------------
void Debugger_DAP::LaunchDAPDebugger(cbProject* project,
                                     const wxString& dap_debugger,
                                     const wxString& dap_port_number)
// ----------------------------------------------------------------------------
{
    Compiler* compiler = nullptr;
    ProjectBuildTarget* target = nullptr;

    SelectCompiler(*project, compiler, target, m_pid_attached);

    m_DapDebuggerPortArgFormat.clear();

    if (!dbg_DAP::FindPortArgFormat(dap_debugger, m_DapDebuggerPortArgFormat))
    {
        m_pLogger->LogDAPMsgType(
            __PRETTY_FUNCTION__,
            __LINE__,
            wxString::Format(
                _("dap Debugger: %s --help found no --port or --connection parameter"),
                dap_debugger),
            dbg_DAP::LogPaneLogger::LineType::Error);
        return;
    }

    m_DapDebuggerPortArgFormat.Replace("<port>", dap_port_number);

    const wxString dapStartCmd =
        wxString::Format("%s %s", dap_debugger, m_DapDebuggerPortArgFormat);

    m_pLogger->LogDAPMsgType(
        __PRETTY_FUNCTION__,
        __LINE__,
        wxString::Format(_("dapStartCmd: %s"), dapStartCmd),
        dbg_DAP::LogPaneLogger::LineType::UserDisplay);

    wxFileName debuggerFN(dap_debugger);
    wxString wdir = debuggerFN.GetPath();

    if (wdir.empty())
        wdir = m_pProject ? m_pProject->GetBasePath() : ".";

    wxExecuteEnv execEnv;
    execEnv.cwd = wdir;

    // Capture Code::Blocks' original environment before adding the
    // DAP-adapter-specific paths.
    wxGetEnvMap(&m_debuggeeEnv);

    // Start the lldb-dap environment from the original environment.
    execEnv.env = m_debuggeeEnv;

#ifndef __WXMAC__
    wxString oldLibPath;
    wxGetEnv(CB_LIBRARY_ENVVAR, &oldLibPath);

    wxString newLibPath =
        GetLibraryPath(oldLibPath, compiler, target, project);

    execEnv.env[CB_LIBRARY_ENVVAR] = newLibPath;

#if defined(__WXMSW__)
    // On Windows, CB_LIBRARY_ENVVAR is PATH.
    //
    // This PATH is exclusively for <DAP>.exe. (ie., lldb_dap.exe).
    // It intentionally puts the directory containing DAP adapter first,
    // so its runtime DLLs and Python support can be found.
    oldLibPath = execEnv.env["PATH"];

    if (dap_debugger.Lower().EndsWith("codelldb.exe"))
    {
        newLibPath = debuggerFN.GetPath();
        newLibPath.Replace("adapter", "lldb");
        newLibPath += ";" + oldLibPath;
    }
    else
    {
        newLibPath = wdir + ";" + oldLibPath;
    }

    execEnv.env["PATH"] = newLibPath;
#endif //__WXMSW__

    if (HasDebugLog())
    {
        m_pLogger->LogDAPMsgType(
            __PRETTY_FUNCTION__,
            __LINE__,
            wxString::Format(
                _("setting lldb-dap execEnv.env[\"%s\"]=%s"),
                CB_LIBRARY_ENVVAR,
                newLibPath),
            dbg_DAP::LogPaneLogger::LineType::Debug);
    }
#endif // !__WXMAC__

    const wxString newPythonHomeSetting =
        GetActiveConfigEx().GetDAP_PythonHomeEnvSetting();

    if (!newPythonHomeSetting.IsEmpty())
    {
        // PYTHONHOME belongs to lldb-dap.exe only. Do not add it to
        // m_debuggeeEnv unless the program being debugged explicitly needs it.
        execEnv.env["PYTHONHOME"] = newPythonHomeSetting;

        wxString pythonBin = newPythonHomeSetting;
        if (wxDirExists(pythonBin + wxFILE_SEP_PATH + "bin"))
            pythonBin << wxFILE_SEP_PATH << "bin";

        if (platform::windows)
            execEnv.env[CB_LIBRARY_ENVVAR] += ";" + pythonBin;
        else
            execEnv.env[CB_LIBRARY_ENVVAR] += ":" + pythonBin;

        if (HasDebugLog())
        {
            m_pLogger->LogDAPMsgType(
                __PRETTY_FUNCTION__,
                __LINE__,
                wxString::Format(
                    _("setting lldb-dap execEnv.env[PYTHONHOME]=%s"),
                    newPythonHomeSetting),
                dbg_DAP::LogPaneLogger::LineType::Debug);
        }
    }

    if (HasDebugLog())
    {
        m_pLogger->LogDAPMsgType(
            __PRETTY_FUNCTION__,
            __LINE__,
            wxString::Format(_("\nlldb-dap execEnv.cwd: %s"), execEnv.cwd),
            dbg_DAP::LogPaneLogger::LineType::Debug);

        for (wxEnvVariableHashMap::iterator it = execEnv.env.begin();
             it != execEnv.env.end();
             ++it)
        {
            m_pLogger->LogDAPMsgType(
                "",
                __LINE__,
                wxString::Format(
                    "lldb-dap execEnv.env[%s]=%s",
                    it->first,
                    it->second),
                dbg_DAP::LogPaneLogger::LineType::Debug);
        }
    }

    m_dapPid = wxExecute(
        dapStartCmd,
        wxEXEC_ASYNC | wxEXEC_MAKE_GROUP_LEADER | wxEXEC_SHOW_CONSOLE,
        nullptr,
        &execEnv);

    m_pLogger->LogDAPMsgType(
        __PRETTY_FUNCTION__,
        __LINE__,
        wxString::Format(
            _("finished dapStartCmd: %s , m_dapPid: %ld"),
            dapStartCmd,
            m_dapPid),
        dbg_DAP::LogPaneLogger::LineType::UserDisplay);
}

// ----------------------------------------------------------------------------
int Debugger_DAP::LaunchDebugger(cbProject* project,
                                 const wxString& dap_debugger,
                                 const wxString& debuggee,
                                 const wxString& dap_port_number,
                                 const wxString& working_dir,
                                 cb_unused int pid,
                                 cb_unused bool bConsole,
                                 cb_unused StartType start_type)
// ----------------------------------------------------------------------------
{
    //(ph 2024/06/09)
    wxString msg; msg << "dap_debugger:" << dap_debugger << "\n";
    msg << "debuggee:" << debuggee << "\n";
    msg << "dap+port_number:" << dap_port_number << "\n";
    msg << "working_dir:" << working_dir << "\n";
    msg.Prepend("Debugger_Dap::LaunchDebugger() ");
    Manager::Get()->GetLogManager()->DebugLog(msg);

    // Reset the client and data
    DAPDebuggerResetData(dbg_DAP::ResetDataType::ResetData_Startup);

    if (dap_debugger.IsEmpty())
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Cannot debug as no debugger executable found (full path)!"), dbg_DAP::LogPaneLogger::LineType::Error);
        return 1;
    }

    if (dap_port_number.IsEmpty())
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("dap_debugger port number is empty!!!!"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
        return 2;
    }

    if ( (not debuggee.IsEmpty()) and (m_pid_attached == 0) ) //(ph 2025/01/23)
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("DEBUGGEE: %s"), debuggee), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    }

    wxBusyCursor cursor;

    if (GetActiveConfigEx().GetFlag(dbg_DAP::DebuggerConfiguration::RunDAPServer))
    {
        LaunchDAPDebugger(project, dap_debugger, dap_port_number);
    }
    else
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("You have configured the debugger so you need to manually run the DAP server on port %s"), dap_port_number), dbg_DAP::LogPaneLogger::LineType::UserDisplay);

        if (dap_port_number.IsEmpty())
        {
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("dap_debugger: %s  port: %s"), dap_debugger, dap_port_number), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
        }
        else
        {
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("dap_debugger: %s  port: <empty>"), dap_debugger), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
        }

        if (!debuggee.IsEmpty())
        {
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("DEBUGGEE: %s"), debuggee), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
        }
    }

    // For this we use socket transport. But you may choose
    // to write your own transport that implements the dap::Transport interface
    // This is useful when the user wishes to use stdin/out for communicating with
    // the dap and not over socket
    dap::SocketTransport * transport = new dap::SocketTransport();
    wxString connection = wxString::Format("tcp://127.0.0.1:%s", dap_port_number);

    if (not transport->Connect(connection, 5))
    {
        if (m_dapPid != 0)
        {
            wxKill(m_dapPid, wxSIGKILL, NULL, wxKILL_CHILDREN);
            m_dapPid = 0;
        }

        wxString msg = wxString::Format("Failed to connect to DAP server.\n using %s" , connection);
        msg << "\nAssure PYTHONHOME environment variable set correctly";
        msg << "\nin Settings/Debugger configuration";
        msg << "\nAssure that the DAP debugger has a --port or --connect parameter.";   // (ph 26/01/19)
        wxMessageBox(msg, "DAP Debugger Plugin", wxICON_ERROR | wxOK | wxCENTRE);
        return 1;
    }

    Debugger_State::AddState(Debugger_State::eDAPState::Connected);
    // construct new client with the transport
    m_dapClient.SetTransport(transport);

    // This part is done in mode **sync**
    //#warning the next stmt may be too soon to set Running
    //?Debugger_State::AddState(Debugger_State::eDAPState::Running); //(ph 2024/06/06)

    // Create the DAP debuggee command line including any parameters
    Compiler * compiler;
    ProjectBuildTarget * target;
    SelectCompiler(*project, compiler, target, m_pid_attached); //(ph 2025/01/23)
    wxString debugeeArgs = m_pid_attached ? wxString() : target->GetExecutionParameters(); //(ph 2025/01/23)
    m_DAP_DebuggeeStartCMD.clear();
    m_DAP_DebuggeeStartCMD.push_back(static_cast<wxString>(debuggee));

    if (!debugeeArgs.IsEmpty())
    {
        Manager::Get()->GetMacrosManager()->ReplaceMacros(debugeeArgs);
        wxArrayString debugeeArgsArray = wxSplit(debugeeArgs, ' ');

        for (wxString param : debugeeArgsArray)
        {
            m_DAP_DebuggeeStartCMD.push_back(param);
        }
    }

    // The protocol starts by us sending an initialize request
    dap::InitializeRequestArguments initArgs;
    initArgs.linesStartAt1 = true;
    initArgs.clientID = "CB_DAP_Plugin";
    initArgs.clientName = "CB_DAP_Plugin";
    initArgs.supportsRunInTerminalRequest = true;
    #ifdef __WXMSW__
    // FIXME (ph#): For windows using CodeLLDB, RunInTerminalRequest stalls debugging. //(ph 2024/12/05)
    //  see OnRunInTerminalRequest() to fix this
        if (dap_debugger.Lower().Contains("codelldb.exe"))
            initArgs.supportsRunInTerminalRequest = false; //(ph 2024/12/05)
    #endif
    m_dapClient.Initialize(&initArgs);
    //    wxString directorySearchPaths = wxEmptyString;
    //    const wxArrayString& pdirs = ParseSearchDirs(project);
    //    for (size_t i = 0; i < pdirs.GetCount(); ++i)
    //    {
    //        directorySearchPaths.Append(pdirs[i]);
    //        directorySearchPaths.Append(wxPATH_SEP);
    //    }
    //
    //    if (!directorySearchPaths.IsEmpty())
    //    {
    //        DoSendCommand(wxString::Format("directory %s", directorySearchPaths));
    //    }
    m_timer_poll_debugger.Start(20);
    return 0;
}

// "====================================================================================================="
// "  ____    _____   ____    _   _    ____        ____    ___    _   _   _____   ____     ___    _      "
// " |  _ \  | ____| | __ )  | | | |  / ___|      / ___|  / _ \  | \ | | |_   _| |  _ \   / _ \  | |     "
// " | | | | |  _|   |  _ \  | | | | | |  _      | |     | | | | |  \| |   | |   | |_) | | | | | | |     "
// " | |_| | | |___  | |_) | | |_| | | |_| |     | |___  | |_| | | |\  |   | |   |  _ <  | |_| | | |___  "
// " |____/  |_____| |____/   \___/   \____|      \____|  \___/  |_| \_|   |_|   |_| \_\  \___/  |_____| "
// "                                                                                                     "
// "====================================================================================================="

// ----------------------------------------------------------------------------
bool Debugger_DAP::RunToCursor(const wxString& filename, int line, const wxString& line_text)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, "Debugger_DAP::RunToCursor", dbg_DAP::LogPaneLogger::LineType::Debug);

    pDAPBreakpoints->RunToCursor(filename, line, line_text);

    if (Debugger_State::IsRunning())
    {
        return false;
    }
    else
    {
        return Debug(false);
    }
}

// ----------------------------------------------------------------------------
void Debugger_DAP::SetNextStatement(const wxString& filename, int line)
// ----------------------------------------------------------------------------
{
    // if not using Codelldb.exe, then not supported yet
    wxString dap_debugger = GetActiveConfigEx().GetDAP_Executable(true);
    if (not dap_debugger.Lower().EndsWith("codelldb.exe"))
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Functionality not supported Yet."), dbg_DAP::LogPaneLogger::LineType::Error);
        return;
    }

    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Functionality only supported for CodeLLDB!"), dbg_DAP::LogPaneLogger::LineType::Error);
    // FIXME (ph#): Check to see if Msys64 and llvm support this yet. //(ph 2024/12/22)
    if (IsStopped())
    {
        //m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format("-break-insert -t & -exec-jump for filename:=>%s<= line:%d", filename, line), dbg_DAP::LogPaneLogger::LineType::Command);
        // From debuggerMI :
        //        AddStringCommand(wxString::Format(_T("-break-insert -t %s:%d"), dbg_mi::AddQuotesIfNeeded(filename).c_str(), line));
        //        CommitRunCommand(wxString::Format(_T("-exec-jump %s:%d"), dbg_mi::AddQuotesIfNeeded(filename).c_str(), line));
        //-int threadId = m_dapClient.GetActiveThreadId();
        int column = 1;
        m_dapClient.GotoTarget(filename, line, column);
    }
}

// ----------------------------------------------------------------------------
void Debugger_DAP::Continue()
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, "Debugger_DAP::Continue", dbg_DAP::LogPaneLogger::LineType::Debug);
    m_dapClient.Continue();
}

// ----------------------------------------------------------------------------
void Debugger_DAP::Next()
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, "Debugger_DAP::Next", dbg_DAP::LogPaneLogger::LineType::Command);
    m_dapClient.Next();
}

// ----------------------------------------------------------------------------
void Debugger_DAP::NextInstruction()
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Functionality not supported yet!"), dbg_DAP::LogPaneLogger::LineType::Error);
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, "NextInstruction", dbg_DAP::LogPaneLogger::LineType::Command);
    // m_dapClient.Next();
}

// ----------------------------------------------------------------------------
void Debugger_DAP::StepIntoInstruction()
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, "", dbg_DAP::LogPaneLogger::LineType::Command);
    m_steppingIntoInstruction = true;
    m_dapClient.StepIn(wxNOT_FOUND, true, dap::SteppingGranularity::INSTRUCTION);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::Step()
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, "", dbg_DAP::LogPaneLogger::LineType::Error);
    m_dapClient.StepIn();
}

// ----------------------------------------------------------------------------
void Debugger_DAP::StepOut()
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, "", dbg_DAP::LogPaneLogger::LineType::Command);
    m_dapClient.StepOut();
}

// ----------------------------------------------------------------------------
void Debugger_DAP::Break()
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, "Debugger_DAP::Break", dbg_DAP::LogPaneLogger::LineType::Command);
    m_dapClient.Pause();
}

// ----------------------------------------------------------------------------
void Debugger_DAP::Stop()
// ----------------------------------------------------------------------------
{
    if (not IsRunning())
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("stop debugger failed as not running!!!"), dbg_DAP::LogPaneLogger::LineType::Error);
        return;
    }

    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("stop debugger"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);

    // Send the disconnect command to the DAP debugger
    m_dapClient.Disconnect(true); // (ph 26/01/20)

    // Give the debugger a little time to finish up and close the console
    wxMilliSleep(100);

    DAPDebuggerResetData(dbg_DAP::ResetDataType::ResetData_Normal);
    UpdateDebugDialogs(false);
}

// ----------------------------------------------------------------------------
bool Debugger_DAP::IsRunning() const
// ----------------------------------------------------------------------------
{
    return (Debugger_State::IsRunning());
}

// ----------------------------------------------------------------------------
bool Debugger_DAP::IsStopped() const
// ----------------------------------------------------------------------------
{
    return (Debugger_State::IsStopped());
}

// ----------------------------------------------------------------------------
bool Debugger_DAP::IsBusy() const
// ----------------------------------------------------------------------------
{
    return (Debugger_State::IsBusy());
}

// ----------------------------------------------------------------------------
void Debugger_DAP::SetExitCode(int code)
// ----------------------------------------------------------------------------
{
    m_exit_code = code;
}

// ----------------------------------------------------------------------------
int Debugger_DAP::GetExitCode() const
// ----------------------------------------------------------------------------
{
    return m_exit_code;
}

//  "================================================================================================"
//  "      ____                          _                      _           _                        "
//  "     | __ )   _ __    ___    __ _  | | __  _ __     ___   (_)  _ __   | |_   ___                "
//  "     |  _ \  | '__|  / _ \  / _` | | |/ / | '_ \   / _ \  | | | '_ \  | __| / __|               "
//  "     | |_) | | |    |  __/ | (_| | |   <  | |_) | | (_) | | | | | | | | |_  \__ \               "
//  "     |____/  |_|     \___|  \__,_| |_|\_\ | .__/   \___/  |_| |_| |_|  \__| |___/               "
//  "                                          |_|                                                   "
//  "                                                                                                "
//  "================================================================================================"

// ----------------------------------------------------------------------------
int Debugger_DAP::GetBreakpointsCount() const
// ----------------------------------------------------------------------------
{
    return pDAPBreakpoints->GetBreakpointsCount();
}

// ----------------------------------------------------------------------------
cb::shared_ptr<cbBreakpoint> Debugger_DAP::GetBreakpoint(int index)
// ----------------------------------------------------------------------------
{
    return pDAPBreakpoints->GetBreakpoint(index);
}

// ----------------------------------------------------------------------------
cb::shared_ptr<const cbBreakpoint> Debugger_DAP::GetBreakpoint(int index) const
// ----------------------------------------------------------------------------
{
    return pDAPBreakpoints->GetBreakpoint(index);
}

// ----------------------------------------------------------------------------
cb::shared_ptr<cbBreakpoint> Debugger_DAP::AddBreakpoint(const wxString & filename, int line)
// ----------------------------------------------------------------------------
{
    // Togle breakpoint from cb Editor
    return pDAPBreakpoints->AddBreakpoint(filename, line);
}

// ----------------------------------------------------------------------------
cb::shared_ptr<cbBreakpoint> Debugger_DAP::UpdateOrAddBreakpoint(const wxString & filename, const int line, const bool bEnable, const int id)
// ----------------------------------------------------------------------------
{
    return pDAPBreakpoints->UpdateOrAddBreakpoint(filename, line, bEnable, id);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::DeleteBreakpoint(cb::shared_ptr<cbBreakpoint> breakpoint)
// ----------------------------------------------------------------------------
{
    pDAPBreakpoints->DeleteBreakpoint(breakpoint);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::DeleteAllBreakpoints()
// ----------------------------------------------------------------------------
{
    pDAPBreakpoints->DeleteAllBreakpoints();
}

// ----------------------------------------------------------------------------
cb::shared_ptr<cbBreakpoint> Debugger_DAP::AddDataBreakpoint(const wxString & dataExpression)
// ----------------------------------------------------------------------------
{
    return pDAPBreakpoints->AddDataBreakpoint(dataExpression);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::UpdateBreakpoint(cb::shared_ptr<cbBreakpoint> breakpoint)
// ----------------------------------------------------------------------------
{
    pDAPBreakpoints->UpdateBreakpoint(breakpoint);
}

// ----------------------------------------------------------------------------
bool Debugger_DAP::ShiftAllFileBreakpoints(const wxString & editorFilename, int startline, int lines)
// ----------------------------------------------------------------------------
{
    return pDAPBreakpoints->ShiftAllFileBreakpoints(editorFilename, startline, lines);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::EnableBreakpoint(cb::shared_ptr<cbBreakpoint> breakpoint, bool bEnable)
// ----------------------------------------------------------------------------
{
    pDAPBreakpoints->EnableBreakpoint(breakpoint, bEnable);
}

// "=============================================================================================="
// "    __        __          _            _                                                      "
// "    \ \      / /   __ _  | |_    ___  | |__     ___   ___                                     "
// "     \ \ /\ / /   / _` | | __|  / __| | '_ \   / _ \ / __|                                    "
// "      \ V  V /   | (_| | | |_  | (__  | | | | |  __/ \__ \                                    "
// "       \_/\_/     \__,_|  \__|  \___| |_| |_|  \___| |___/                                    "
// "                                                                                              "
// "=============================================================================================="

// ----------------------------------------------------------------------------
void Debugger_DAP::UpdateDAPWatches(int updateType)
// ----------------------------------------------------------------------------
{
    // unused
    pDAPWatches->UpdateDAPWatches(updateType);
}

// ----------------------------------------------------------------------------
cb::shared_ptr<cbWatch> Debugger_DAP::AddWatch(const wxString& symbol, bool update)
// ----------------------------------------------------------------------------
{
    // external call from cbPlugin interface or debugger menu handler
    cb::shared_ptr<cbWatch> pWatch = pDAPWatches->AddWatch(symbol, update);
    if (pWatch and update)
        UpdateWatch(pWatch);
    return pWatch;
}

// ----------------------------------------------------------------------------
cb::shared_ptr<cbWatch> Debugger_DAP::AddWatch(dbg_DAP::DAPWatch* pWatch, cb_unused bool update)
// ----------------------------------------------------------------------------
{
    //-return pDAPWatches->AddWatch(pWatch, update); // (ph 25/04/10)
    pDAPWatches->AddWatch(pWatch, update);
    if (pWatch and update)
    {
        cb::shared_ptr<cbWatch> watchPtr(pWatch); // Implicit upcast
        UpdateWatch(watchPtr);
    }
    return (static_cast<shared_ptr<cbWatch>>(pWatch));
}

// ----------------------------------------------------------------------------
void Debugger_DAP::DeleteWatch(cb::shared_ptr<cbWatch> watch)
// ----------------------------------------------------------------------------
{
    pDAPWatches->DeleteWatch(watch);
}

// ----------------------------------------------------------------------------
bool Debugger_DAP::HasWatch(cb::shared_ptr<cbWatch> watch)
// ----------------------------------------------------------------------------
{
    return pDAPWatches->HasWatch(watch);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::ShowWatchProperties(cb::shared_ptr<cbWatch> watch)
// ----------------------------------------------------------------------------
{
    pDAPWatches->ShowWatchProperties(watch, pDAPCallStack);
}

// ----------------------------------------------------------------------------
bool Debugger_DAP::SetWatchValue(cb::shared_ptr<cbWatch> watch, const wxString & value)
// ----------------------------------------------------------------------------
{
    return pDAPWatches->SetWatchValue(watch, value);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::ExpandWatch(cb::shared_ptr<cbWatch> watch)
// ----------------------------------------------------------------------------
{
    pDAPWatches->ExpandWatch(watch);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::CollapseWatch(cb::shared_ptr<cbWatch> watch)
// ----------------------------------------------------------------------------
{
    pDAPWatches->CollapseWatch(watch);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::UpdateWatch(cb_unused cb::shared_ptr<cbWatch> watch)
// ----------------------------------------------------------------------------
{
    // Update watch from menu via watchesdlg::OnMenuUPdate()
    //-pDAPWatches->UpdateSymbolWatch(watch, pDAPCallStack);
    pDAPWatches->UpdateSymbolWatch(watch, pDAPCallStack, wxRect()); // (ph 26/10/05)

}

// ----------------------------------------------------------------------------
void Debugger_DAP::DoWatches(DBG_DAP_CallStack* pDAPCallStack)
// ----------------------------------------------------------------------------
{
    pDAPWatches->DoWatches(pDAPCallStack);
}

// "================================================================================================"
// "     __  __                                               ____                                  "
// "    |  \/  |   ___   _ __ ___     ___    _ __   _   _    |  _ \    __ _   _ __     __ _    ___  "
// "    | |\/| |  / _ \ | '_ ` _ \   / _ \  | '__| | | | |   | |_) |  / _` | | '_ \   / _` |  / _ \ "
// "    | |  | | |  __/ | | | | | | | (_) | | |    | |_| |   |  _ <  | (_| | | | | | | (_| | |  __/ "
// "    |_|  |_|  \___| |_| |_| |_|  \___/  |_|     \__, |   |_| \_\  \__,_| |_| |_|  \__, |  \___| "
// "                                                |___/                             |___/         "
// "================================================================================================"

// ----------------------------------------------------------------------------
cb::shared_ptr<cbWatch> Debugger_DAP::AddMemoryRange(uint64_t llAddress, uint64_t llSize, const wxString& symbol, bool update)
// ----------------------------------------------------------------------------
{
    /// No calls or interface exists for AddMemoryRange in either cdb/gdb or debuggerMI //(ph 2024/11/02)
    return pDAPWatches->AddMemoryRange(llAddress, llSize, symbol, update);
}

// "===================================================================================================="
// "     ____    _____      _       ____   _  __       __    _____   ____       _      __  __   _____   "
// "    / ___|  |_   _|    / \     / ___| | |/ /      / /   |  ___| |  _ \     / \    |  \/  | | ____|  "
// "    \___ \    | |     / _ \   | |     | ' /      / /    | |_    | |_) |   / _ \   | |\/| | |  _|    "
// "     ___) |   | |    / ___ \  | |___  | . \     / /     |  _|   |  _ <   / ___ \  | |  | | | |___   "
// "    |____/    |_|   /_/   \_\  \____| |_|\_\   /_/      |_|     |_| \_\ /_/   \_\ |_|  |_| |_____|  "
// "                                                                                                    "
// "===================================================================================================="

// ----------------------------------------------------------------------------
int Debugger_DAP::GetStackFrameCount() const
// ----------------------------------------------------------------------------
{
    return pDAPCallStack->GetStackFrameCount();
}

// ----------------------------------------------------------------------------
cb::shared_ptr<const cbStackFrame> Debugger_DAP::GetStackFrame(int index) const
// ----------------------------------------------------------------------------
{
    return pDAPCallStack->GetStackFrame(index);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::SwitchToFrame(int number)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("SwitchToFrame: %d"), number), dbg_DAP::LogPaneLogger::LineType::Debug);
    pDAPWatches->DAPDebuggerResetData(dbg_DAP::ResetDataType::ResetData_All); //(ph 2024/05/31)
    pDAPCallStack->SwitchToFrame(number);
}

// ----------------------------------------------------------------------------
int Debugger_DAP::GetActiveStackFrame() const
// ----------------------------------------------------------------------------
{
    return pDAPCallStack->GetActiveStackFrame();
}

// "==============================================================================================="
// "     _____   _                                 _                                               "
// "    |_   _| | |__    _ __    ___    __ _    __| |  ___                                         "
// "      | |   | '_ \  | '__|  / _ \  / _` |  / _` | / __|                                        "
// "      | |   | | | | | |    |  __/ | (_| | | (_| | \__ \                                        "
// "      |_|   |_| |_| |_|     \___|  \__,_|  \__,_| |___/                                        "
// "                                                                                               "
// "==============================================================================================="

// ----------------------------------------------------------------------------
int Debugger_DAP::GetThreadsCount() const
// ----------------------------------------------------------------------------
{
    return pDAPCallStack->GetThreadsCount();
}

// ----------------------------------------------------------------------------
cb::shared_ptr<const cbThread> Debugger_DAP::GetThread(int index) const
// ----------------------------------------------------------------------------
{
    return pDAPCallStack->GetThread(index);
}

// ----------------------------------------------------------------------------
bool Debugger_DAP::SwitchToThread(int thread_number)
// ----------------------------------------------------------------------------
{
    return pDAPCallStack->SwitchToThread(thread_number);
}

// "============================================================================
// "     _____                   _     _____   _                                                   "
// "    |_   _|   ___     ___   | |   |_   _| (_)  _ __    ___                                     "
// "      | |    / _ \   / _ \  | |     | |   | | | '_ \  / __|                                    "
// "      | |   | (_) | | (_) | | |     | |   | | | |_) | \__ \                                    "
// "      |_|    \___/   \___/  |_|     |_|   |_| | .__/  |___/                                    "
// "                                              |_|                                              "
// =============================================================================

// ----------------------------------------------------------------------------
bool Debugger_DAP::ShowValueTooltip(int style)
// ----------------------------------------------------------------------------
{
    // Determine if a watch tooltip can be shown or not

    //    if (!m_pProcess || !IsStopped())
    //return false;
    //    if (!m_State.HasDriver() || !m_State.GetDriver()->IsDebuggingStarted())
    //        return false;
    //
    if (not GetActiveConfigEx().GetFlag(dbg_DAP::DebuggerConfiguration::EvalExpression))
        return false;
    if (style != wxSCI_C_DEFAULT && style != wxSCI_C_OPERATOR && style != wxSCI_C_IDENTIFIER &&
        style != wxSCI_C_WORD2 && style != wxSCI_C_GLOBALCLASS  && style != wxSCI_C_WXSMITH &&
        style != wxSCI_F_IDENTIFIER)
    {
        return false;
    }

    // Called from cbPlugin.cpp to determine if Tooltips are allowed
    if ( (not (m_dapPid > 0)) or (not Debugger_State::IsStopped())
         or (not Debugger_State::IsRunning()) or (not Debugger_State::IsConnected()) )
        return false;

    return true;
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnValueTooltip(const wxString& symbol, const wxRect& evalRect)
// ----------------------------------------------------------------------------
{
    // **Debugging**
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("token: %s"), symbol), dbg_DAP::LogPaneLogger::LineType::Debug);

    // create the tooltip watch
    bool ok = AddTooltipWatch(symbol,evalRect);

    if (not ok)
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("token: %s creation failed."), symbol), dbg_DAP::LogPaneLogger::LineType::Debug);

    return;
}
// ----------------------------------------------------------------------------
bool Debugger_DAP::AddTooltipWatch(const wxString& symbol, wxRect const& rect)
// ----------------------------------------------------------------------------
{
    // **Debugging**
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("token: %s"), symbol), dbg_DAP::LogPaneLogger::LineType::Debug);

    // Invoked from Debugger_DAP::OnValueToolTip()

    // create watch and possibly update it
    cb::shared_ptr<cbWatch> pWatch = pDAPWatches->AddWatch(symbol, /*d*/false);
    cb::shared_ptr<dbg_DAP::DAPWatch> pDAPWatch = cb::static_pointer_cast<dbg_DAP::DAPWatch>(pWatch);
    pDAPWatch->SetForTooltip(true);

    if (pWatch)
    {
        pDAPWatches->InitializeTooltipWatch(pWatch, pDAPCallStack, rect);
    }

    if (pDAPWatch)
        return true;

    return false;
}

// ----------------------------------------------------------------------------
void Debugger_DAP::EvaluateExpressionCallback(bool success, const wxString& result, const wxString& type, int variablesReference, const wxString& text,cb_unused const wxRect& evalRect)
// ----------------------------------------------------------------------------
{
    /// Not used, but works; (was a prototype) // (ph 26/09/26)

    // Shows result of EvaluateExpressionWithCallback() in tooltip

    wxString output;
    if (!success) {
        output << "ERROR: failed to evaluate expression: `" << text << "`";
        // AddLog(output);
        Manager::Get()->GetLogManager()->DebugLogError(output);
        return;
    }
    output << text << " = " << result << " [" << type << "]. variablesReference: " << variablesReference;
    // AddLog(output);
    Manager::Get()->GetLogManager()->DebugLog(output);

    wxString value = wxString();
    if (result.StartsWith("wxString @"))
    {
        value = result.Mid(10);
    }

    cb::shared_ptr<dbg_DAP::DAPWatch> pWatch(new dbg_DAP::DAPWatch(m_pProject, m_pLogger, text, true,true));
    pWatch->SetValue(result);
    if (value.Length())
        pWatch->SetValue(value);
    pWatch->SetType(type);
    pWatch->SetDAPVariableReference(variablesReference);
}
// ----------------------------------------------------------------------------
void Debugger_DAP::EvaluateExpressionWithCallback(const wxString& token, const wxRect& evalRect)
// ----------------------------------------------------------------------------
{
    /// not called from anywhere (was a prototype) // (ph 26/09/26)

    int activeStackFrame = pDAPCallStack->GetActiveStackFrame();
    if (activeStackFrame < 0) return; //(ph 2025/01/26)

    cbStackFrame::ConstPointer pStackFrame = pDAPCallStack->GetStackFrame(activeStackFrame);
    const dbg_DAP::cbStackFrameXtn* pXtn = static_cast<const dbg_DAP::cbStackFrameXtn*>(pStackFrame.get());
    int stackID = 0;
    if (pXtn)
        stackID = pXtn->GetDAPStackId();
    m_dapClient.EvaluateExpression(
        token, stackID, dap::EvaluateContext::HOVER,
        [this, token, evalRect](bool success, const wxString& result, const wxString& type, int variablesReference) {
            EvaluateExpressionCallback(success, result, type, variablesReference, token, evalRect);
        }
    );
}

// =============================================================================
//      ___                _            __  __
//     | __|_ ____ _ _ __ (_)_ _  ___  |  \/  |___ _ __  ___ _ _ _  _
//     | _|\ \ / _` | '  \| | ' \/ -_) | |\/| / -_) '  \/ _ \ '_| || |
//     |___/_\_\__,_|_|_|_|_|_||_\___| |_|  |_\___|_|_|_\___/_|  \_, |
//                                                               |__/
// =============================================================================
// (ph 26/10/22) AI
// ----------------------------------------------------------------------------
void Debugger_DAP::GetMemoryWithCallback(const wxString& tokenStr,
                                         const int count)
// ----------------------------------------------------------------------------
{
    // The existing name is retained to avoid changing callers.
    // Results now arrive through OnReadMemoryResponse().

    if (count <= 0)
        return;

    if (!supportsReadMemoryRequest)
    {
        Manager::Get()->GetLogManager()->DebugLogError(
            wxT("The debug adapter does not advertise readMemory support."));
        return;
    }

    wxString memoryReference = tokenStr;
    memoryReference.Trim(true);
    memoryReference.Trim(false);

    if (memoryReference.empty())
        return;

    if (!memoryReference.Lower().StartsWith(wxT("0x")))
    {
        Manager::Get()->GetLogManager()->DebugLogError(
            wxT("This native memory-read path currently requires a ")
            wxT("hexadecimal address beginning with 0x."));
        return;
    }

    unsigned long long address = 0;

    if (!memoryReference.Mid(2).ToULongLong(&address, 16))
    {
        Manager::Get()->GetLogManager()->DebugLogError(
            wxT("Invalid hexadecimal memory address."));
        return;
    }

    memoryReference = wxT("0x") + memoryReference.Mid(2);

    m_dapClient.ReadMemory(memoryReference, 0, count);

}//end GetMemoryWithCallback
// ----------------------------------------------------------------------------
void Debugger_DAP::GetMemoryWithCallbackDeprecated(const wxString& tokenStr,
                                         const int count)
// ----------------------------------------------------------------------------
{
    if (tokenStr.empty())
        return;

    const int activeStackFrame = pDAPCallStack->GetActiveStackFrame();
    if (activeStackFrame < 0)
        return;

    cbStackFrame::ConstPointer pStackFrame =
        pDAPCallStack->GetStackFrame(activeStackFrame);

    if (!pStackFrame)
        return;

    const dbg_DAP::cbStackFrameXtn* pXtn =
        static_cast<const dbg_DAP::cbStackFrameXtn*>(pStackFrame.get());

    if (!pXtn)
        return;

    const int stackID = pXtn->GetDAPStackId();

    wxString command;

    if (tokenStr.StartsWith(wxT("$$")))
    {
        if (tokenStr.Length() <= 2)
            return;

        // Preserve the existing behavior:
        // $$eax -> p/x $eax
        //
        // This prints the register value; it does not read the memory
        // pointed to by the register.
        command = wxT("p/x ");
        command += tokenStr.Mid(1);
    }
    else if (tokenStr.StartsWith(wxT("?")))
    {
        if (tokenStr.Length() <= 1)
            return;

        // Preserve the existing behavior:
        // ?<command> -> execute <command>.
        command = tokenStr.Mid(1);
    }
    else
    {
        if (count <= 0)
            return;

        // Read 'count' one-byte items, displayed in hexadecimal.
        command = wxString::Format(
            wxT("memory read --size 1 --format x --count %d "),
            count);

        command += tokenStr;
    }

    // Force LLDB command execution rather than C/C++ expression evaluation.
    // This assumes lldb-dap's default commandEscapePrefix: a backtick.
    wxString expression = command;

    if (!expression.StartsWith(wxT("`")))
        expression.Prepend(wxT("`"));

    m_dapClient.EvaluateExpression(
        expression,
        stackID,
        dap::EvaluateContext::REPL,
        [this, command](bool success,
                        const wxString& result,
                        const wxString& type,
                        int variablesReference)
        {
            GetMemoryCallbackDeprecated(
                success,
                result,
                type,
                variablesReference,
                command);
        });
}
// ----------------------------------------------------------------------------
void Debugger_DAP::GetMemoryCallbackDeprecated(bool success,
                                    const wxString& result,
                                    const wxString& type,
                                    int variablesReference,
                                    const wxString& text)
// ----------------------------------------------------------------------------
{
    // Retained for compatibility with the existing callback signature.
    (void)variablesReference;

    // Log the request and response, but do not pass this decorated text
    // to the memory parser.
    wxString output;
    output << text << wxT(" = ") << result;

    if (!type.empty())
        output << wxT(" [") << type << wxT("]");

    if (success)
    {
        Manager::Get()->GetLogManager()->DebugLog(output);
    }
    else
    {
        wxString errorOutput;
        errorOutput << wxT("ERROR: memory/command request failed\n");
        errorOutput << output;

        Manager::Get()->GetLogManager()->DebugLogError(errorOutput);
    }

    cbExamineMemoryDlg* pDlg =
        Manager::Get()->GetDebuggerManager()->GetExamineMemoryDialog();

    if (!pDlg)
        return;

    wxWindow* pMemoryWin = pDlg->GetWindow();

    if (!pMemoryWin || !pMemoryWin->IsShownOnScreen())
        return;

    // A failed evaluation is an error message, not a memory dump.
    if (!success)
    {
        pDlg->Begin();
        pDlg->Clear();

        if (result.empty())
            pDlg->AddError(wxT("Memory/command request failed."));
        else
            pDlg->AddError(result);

        pDlg->End();
        return;
    }

    const wxString addrStr = pDlg->GetBaseAddress();
    const uint64_t count = pDlg->GetBytes();

    if (addrStr.empty() || count == 0)
        return;

    pDlg->Begin();
    pDlg->Clear();

    bool displayedAnything = false;

    // Important: parse only the actual LLDB result.
    // Do not parse "text = result" from the logging string.
    wxArrayString lines = GetArrayFromString(result, wxT('\n'));

    for (size_t i = 0; i < lines.GetCount(); ++i)
    {
        wxString line = lines[i];
        line.Trim(true);
        line.Trim(false);

        if (line.empty())
            continue;

        wxString addr;
        std::vector<uint8_t> values;

        if (ParseExamineMemoryLine(addr, values, line))
        {
            for (uint8_t value : values)
            {
                const wxString hexByte = wxString::Format(
                    wxT("%02x"),
                    static_cast<unsigned int>(value));

                // Preserve the dialog API usage from the existing code:
                // pass the parsed line address for each byte in that line.
                pDlg->AddHexByte(addr, hexByte);
            }

            displayedAnything = true;
        }
        else
        {
            // Preserve errors and other command output instead of trying
            // to interpret them as bytes.
            pDlg->AddError(line);
            displayedAnything = true;
        }
    }

    if (!displayedAnything)
        pDlg->AddError(wxT("The memory/command request returned no output."));

    pDlg->End();
}

//ParseExamineMemoryLine()
//This version accepts both of these forms:
//  0x22ffc0: 0xf0 0xff 0x22 0x00
//  0x85267a0 <RS485TxTask::taskProc()::rcptBuf>: 0x00 0x01 0x02 0x03
//
//It also permits trailing ASCII output after the hexadecimal byte tokens.
// ----------------------------------------------------------------------------
bool Debugger_DAP::ParseExamineMemoryLine(wxString& resultAddr,
                                            std::vector<uint8_t>& resultValues,
                                                const wxString& outputLine)
// ----------------------------------------------------------------------------
{
    resultAddr.clear();
    resultValues.clear();

    wxString line = outputLine;
    line.Trim(true);
    line.Trim(false);

    if (line.empty())
        return false;

    if (!line.Lower().StartsWith(wxT("0x")))
        return false;

    // Extract the address before whitespace, ':' or a symbolic label.
    size_t addressEnd = 0;

    while (addressEnd < line.Length())
    {
        const wxChar ch = line[addressEnd];

        if (ch == wxT(' ')  ||
            ch == wxT('\t') ||
            ch == wxT(':')  ||
            ch == wxT('<'))
        {
            break;
        }

        ++addressEnd;
    }

    const wxString address = line.Left(addressEnd);

    if (address.Length() <= 2)
        return false;

    // Validate the address without changing its displayed representation.
    unsigned long long numericAddress = 0;

    if (!address.Mid(2).ToULongLong(&numericAddress, 16))
        return false;

    wxString remainder = line.Mid(addressEnd);
    remainder.Trim(false);

    // Optional symbolic label:
    // <RS485TxTask::taskProc()::rcptBuf>
    //
    // Do not split at the first ':' because the label may contain '::'.
    if (remainder.StartsWith(wxT("<")))
    {
        const int labelEnd = remainder.Find(wxT('>'));

        if (labelEnd == wxNOT_FOUND)
            return false;

        remainder = remainder.Mid(
            static_cast<size_t>(labelEnd) + 1);

        remainder.Trim(false);
    }

    // The address or symbolic label must be followed by ':'.
    if (!remainder.StartsWith(wxT(":")))
        return false;

    const wxString memory = remainder.Mid(1);

    wxStringTokenizer tokens(memory, wxT(" \t\r\n"));
    std::vector<uint8_t> parsedValues;

    while (tokens.HasMoreTokens())
    {
        const wxString token = tokens.GetNextToken();

        // Each byte must be exactly 0xNN.
        // Stop at trailing ASCII or other non-byte text.
        if (token.Length() != 4 ||
            !token.Lower().StartsWith(wxT("0x")))
        {
            break;
        }

        unsigned long value = 0;

        if (!token.Mid(2).ToULong(&value, 16) || value > 0xff)
            break;

        parsedValues.push_back(static_cast<uint8_t>(value));
    }

    if (parsedValues.empty())
        return false;

    resultAddr = address;
    resultValues.swap(parsedValues);

    return true;
}//end ParseExamineMemoryLine()
// ----------------------------------------------------------------------------
void Debugger_DAP::SendCommand(const wxString& cmd, cb_unused bool debugLog)
// ----------------------------------------------------------------------------
{
    // Send a user command from the Debugger log tab command box to the debugger.
    // NOTE: The debugLog param is always set to true below and prints to
    //      the Code::Blocks Debug log tab.

    if(not Debugger_State::IsRunning())
    {
        wxString message(_("Command will not be executed because the debugger is not running!"));
        Log(message);
        DebugLog(message);
        return;
    }
    if(not Debugger_State::IsStopped())
    {
        wxString message(_("Command will not be executed because the debugger/debuggee is not paused/interupted!"));
        Log(message);
        DebugLog(message);
        return;
    }

    if (cmd.empty())
        return;

    // Execute a command from the Debugger Command box
    SendCommandWithCallback(cmd, /*debugLog*/true);
}
// ----------------------------------------------------------------------------
void Debugger_DAP::SendCommandWithCallback(const wxString& cmdStr, bool debugLog) //(ph 2024/10/10)
// ----------------------------------------------------------------------------
{
    // Send a user command to be evaluated and output returned to a callback

    int activeStackFrame = pDAPCallStack->GetActiveStackFrame();
    if (activeStackFrame < 0) return; //Happens when AttachToProcess() has no stack frame yet.
    cbStackFrame::ConstPointer pStackFrame = pDAPCallStack->GetStackFrame(activeStackFrame);
    const dbg_DAP::cbStackFrameXtn* pXtn = static_cast<const dbg_DAP::cbStackFrameXtn*>(pStackFrame.get());
    int stackID = 0;
    if (cmdStr.empty()) return;
    wxString exprsn = cmdStr;
    // We'll need the current stack id to use as the lldb environment
    if (pXtn)
        stackID = pXtn->GetDAPStackId();

    // Hand the client our info and a function to execute using our environment
    // See the next function below for the results of the callback.

    m_dapClient.EvaluateExpression( exprsn, stackID, dap::EvaluateContext::REPL,
        [this, exprsn, debugLog](bool success, const wxString& result, const wxString& type, int variablesReference)
        {
            SendCommandCallback(success, result, type, variablesReference, exprsn, debugLog);
        }
    );
}//end SendCommandWithCallback
// ----------------------------------------------------------------------------
void Debugger_DAP::SendCommandCallback(bool success, const wxString& result, const wxString& type, cb_unused int variablesReference, const wxString& text, bool debugLog)
// ----------------------------------------------------------------------------
{   //(ph 2024/10/19)

    // print the output of the user debugger command

    if (not debugLog) return;

    wxString output;
    if (not success)
        output << "ERROR: failed to evaluate expression\n";
    // create a convenience string from the DAP json results
    output << text << " = " << result;
    if (type.Length()) output << " [" << type  << "]"; //-variablesReference: " << variablesReference;

    wxArrayString lines = GetArrayFromString(output, _T('\n'));
    LogManager* pLogMgr = Manager::Get()->GetLogManager();
    for (unsigned int i = 0; i < lines.GetCount(); ++i)
    {
        if (lines[i].Lower().StartsWith("error: "))
            pLogMgr->DebugLogError(lines[i]);
        else
            pLogMgr->DebugLog(lines[i]);
    }
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, output, dbg_DAP::LogPaneLogger::LineType::UserDisplay);

}//end SendCommandCallback

// "================================================================================================"
// "     ____                                                                                       "
// "    |  _ \   _ __    ___     ___    ___   ___   ___                                             "
// "    | |_) | | '__|  / _ \   / __|  / _ \ / __| / __|                                            "
// "    |  __/  | |    | (_) | | (__  |  __/ \__ \ \__ \                                            "
// "    |_|     |_|     \___/   \___|  \___| |___/ |___/                                            "
// "                                                                                                "
// "================================================================================================"


// ----------------------------------------------------------------------------
void Debugger_DAP::AttachToProcess(const wxString& pid)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("AttachToProcess"), dbg_DAP::LogPaneLogger::LineType::Error);

    m_pProject = NULL;

    long number;
    if (not pid.ToLong(&number))
        return;

    m_pid_attached = number;

    StartDebugger(m_pProject, StartTypeUnknown);
    std::vector<wxString> arguments;
    arguments.push_back(wxString::Format("%ld", number));
    m_dapClient.Attach(number, arguments);

    return;
}
// ----------------------------------------------------------------------------
void Debugger_DAP::OnAttachToProcessResponse(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    dap::AttachResponse* resp = event.GetDapResponse()->As<dap::AttachResponse>();
    if (resp)
    {
        if (resp->success)
        {
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Attach succeeded!"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
            // You can update your UI or state here
            // enable the debug command window
            Debugger_State::AddState(Debugger_State::eDAPState::Running); //(ph 2024/06/06)
            // This does not enable the debug menus
            Debugger_State::AddState(Debugger_State::eDAPState::Stopped); //(ph 2024/06/05)
            m_dapPid = m_pid_attached;
            SwitchToDebuggingLayout();
        }
        else
        {
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("Attach failed: %s"), resp->message), dbg_DAP::LogPaneLogger::LineType::Error);
            wxMessageBox("Failed to attach: " + resp->message, "DAP", wxICON_ERROR | wxOK | wxOK_DEFAULT | wxCENTRE);
            // Reset state or notify user
            m_pid_attached = 0;
        }
    }
}
// ----------------------------------------------------------------------------
void Debugger_DAP::DetachFromProcess()
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("DetachFromProcess"), dbg_DAP::LogPaneLogger::LineType::Error);
    //-    AddStringCommand(wxString::Format("-target-detach %ld", m_executor.GetAttachedPID()));

    if (!IsAttachedToProcess() || !IsRunning())        // (ph 25/10/26)
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Cannot detach, not attached to a process or debugger not running."),
                    dbg_DAP::LogPaneLogger::LineType::Error);
        return;
    }

    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Detaching from process..."),
         dbg_DAP::LogPaneLogger::LineType::UserDisplay);

    // Send the disconnect request with terminateDebuggee set to false.
    // This tells the debug adapter to detach without killing the process.
    m_dapClient.Disconnect(false);

    // The OnTerminated or OnConnectionError event will handle the cleanup.
    m_pid_attached = 0;
}

// ----------------------------------------------------------------------------
bool Debugger_DAP::IsAttachedToProcess() const
// ----------------------------------------------------------------------------
{
    // Gets called way too much, so message removed.
    return m_pid_attached != 0; //(ph 2025/01/24) enables debugger menus
    //-return false; //(ph 2025/01/24)
}

//=============================================================================
//       __  ___  _
//      /  |/  / (_) ___   ____
//     / /|_/ / / / (_-<  / __/
//    /_/  /_/ /_/ /___/  \__/
//
//=============================================================================

// ----------------------------------------------------------------------------
void Debugger_DAP::ConvertDirectory(wxString& cb_unused str, cb_unused wxString base, cb_unused bool relative)
// ----------------------------------------------------------------------------
{
    //    dbg_DAP::ConvertDirectory(str, base, relative);

    wxUnusedVar(str);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::RequestUpdate(DebugWindows window)
// ----------------------------------------------------------------------------
//  called from cbplugin.h
{   //(ph 2024/06/13)

    // Update the User interface windows by issuing get requests to wxDAP client (Client.cpp)
    // The DAP response code will update the windows.

    if ( (not IsRunning()) or (not IsStopped()) ) return;

    switch (window)
    {
        case Backtrace:
        {
            m_dapClient.GetFrames(); //(ph 2024/08/06)
            break;
        }

        case Threads:
        {
            //m_actions.Add(new dbg_DAP::DAPGenerateThreadsList(m_threads, m_current_frame.GetThreadId(), m_pLogger));
            m_dapClient.GetThreads(); //(ph 2024/06/13)
            break;
        }

        case CPURegisters:
        {
            // ask for Register values only when the CPU Registers window is shown
            cbCPURegistersDlg* pDlg = Manager::Get()->GetDebuggerManager()->GetCPURegistersDialog();
            wxWindow* pWindow = pDlg->GetWindow();
            if ((not pWindow) or (not pWindow->IsShownOnScreen()) )
                break;
            if (pDAPRegisters and pDAPRegisters->GetRegistersCount() )
                pDlg->Clear();
            // Get the DAP stack id from cbStackFrame extension, (this is not the cb stack index)
            int activeStackFrame = pDAPCallStack->GetActiveStackFrame();
            if (activeStackFrame < 0) return; //(ph 2025/01/26)

            cbStackFrame::ConstPointer pStackFrame = pDAPCallStack->GetStackFrame(activeStackFrame);
            const dbg_DAP::cbStackFrameXtn* pXtn = static_cast<const dbg_DAP::cbStackFrameXtn*>(pStackFrame.get());
            int dapStackID = 0;
            if (pXtn)
            {
                dapStackID = pXtn->GetDAPStackId();
                m_dapClient.GetScopes(dapStackID);
            }
            break;
        }

        case Disassembly:
        {
            //-wxWindow* pDisasmWin =  wxFindWindowByName(_("Disassembly"));
            wxWindow* pDisasmWin = Manager::Get()->GetDebuggerManager()->GetDisassemblyDialog()->GetWindow();
            if ((not pDisasmWin) or (not pDisasmWin->IsShownOnScreen()) ) break;
            //                wxString flavour = GetActiveConfigEx().GetDisassemblyFlavorCommand();
            //                m_actions.Add(new dbg_DAP::DAPDisassemble(flavour, m_pLogger));
            int activeStackFrame = pDAPCallStack->GetActiveStackFrame();
            if (activeStackFrame < 0) return; //(ph 2025/01/26)

            cbStackFrame::ConstPointer pStackFrame = pDAPCallStack->GetStackFrame(activeStackFrame);
            uint64_t addr = pStackFrame->GetAddress();
            m_dapClient.GetDisassemble(addr, 0, 0, 16,true );
            break;
        }

        case ExamineMemory:
        {
            cbExamineMemoryDlg* pDlg = Manager::Get()->GetDebuggerManager()->GetExamineMemoryDialog();
            wxWindow* pMemoryWin = Manager::Get()->GetDebuggerManager()->GetExamineMemoryDialog()->GetWindow();
            if ((not pMemoryWin) or (not pMemoryWin->IsShownOnScreen()) ) break;
            wxString addrStr = pDlg->GetBaseAddress();
            uint64_t count = pDlg->GetBytes();
            if (addrStr.empty()or (count == 0))
                break;
            GetMemoryWithCallback(addrStr, count);
            break;
        }

        case MemoryRange:
        {
            //            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("DebugWindows MemoryRange called!!"), dbg_DAP::LogPaneLogger::LineType::Error);
            //#ifdef __MINGW32__
            //            if (IsDebuggerPresent())
            //            {
            //                DebugBreak();
            //            }
            //#endif // __MINGW32__
            break;
        }

        case Watches:
        {
            //            if (IsWindowReallyShown(Manager::Get()->GetDebuggerManager()->GetWatchesDialog()->GetWindow()))
            //            {
            //                DoWatches();
            //            }
            break;
        }

        default:
             break;
    }//endSwitch
}//end RequestUpdate

// ----------------------------------------------------------------------------
void Debugger_DAP::StripQuotes(wxString & str)
// ----------------------------------------------------------------------------
{
    if ((str.GetChar(0) == '\"') && (str.GetChar(str.Length() - 1) == '\"'))
    {
        str = str.Mid(1, str.Length() - 2);
    }
}

// ----------------------------------------------------------------------------
void Debugger_DAP::DAPDebuggerResetData(dbg_DAP::ResetDataType bClearAllData)
// ----------------------------------------------------------------------------
{
    //-Debugger_State::AddState(Debugger_State::eDAPState::NotConnected);
    Debugger_State::RemoveState(Debugger_State::eDAPState::Connected);
    m_timer_poll_debugger.Stop();
    pDAPCallStack->DAPDebuggerResetData(bClearAllData);
    pDAPBreakpoints->DAPDebuggerResetData(bClearAllData);
    m_dapClient.Reset();

    if (m_dapPid != 0)
    {
        wxKill(m_dapPid, wxSIGKILL, NULL, wxKILL_CHILDREN);
        m_dapPid = 0;
    }

    ClearActiveMarkFromAllEditors();
    MarkAsStopped();
    // Notify debugger plugins for end of debug session
    PluginManager * plm = Manager::Get()->GetPluginManager();
    CodeBlocksEvent evt(cbEVT_DEBUGGER_FINISHED);
    plm->NotifyPlugins(evt);
    if (not m_appShutDown) //Switch layout logs msg and causes crash while shutting down.
        SwitchToPreviousLayout();

    cbCPURegistersDlg* pDialogCPURegisters = Manager::Get()->GetDebuggerManager()->GetCPURegistersDialog();
    if (pDialogCPURegisters)
    {
        pDialogCPURegisters->Clear();
    }

    cbDisassemblyDlg* pDialogDisassembly = Manager::Get()->GetDebuggerManager()->GetDisassemblyDialog();
    if (pDialogDisassembly)
    {
        cbStackFrame sf;
        pDialogDisassembly->Clear(sf);
    }

    cbThreadsDlg * pDialogThreads = Manager::Get()->GetDebuggerManager()->GetThreadsDialog(); //(ph 2024/06/15)
    if (pDialogThreads)
    {
        pDAPCallStack->ClearThreads(); //Threads are part of callstack
    }

    //(ph 2024/10/05) ExamineMemory
    cbExamineMemoryDlg* pDialogExamineMemory = Manager::Get()->GetDebuggerManager()->GetExamineMemoryDialog();
    if (pDialogExamineMemory)
    {
        pDialogExamineMemory->SetBaseAddress("");
        pDialogExamineMemory->Clear();
        wxWindow* pWindow = pDialogExamineMemory->GetWindow();
        if (pWindow)
        {
            //Modify the example "(e.g. 0x40" text //(ph 2024/10/15)
            wxString text = "(e.g. 0x401060, or &&variable, or $$eax)";
            wxStaticText* pLabel = wxDynamicCast(pWindow->FindWindowByLabel(text, pWindow), wxStaticText);
            if (pLabel)
            {
                // pLabel won't be found again after this change
                text = text.RemoveLast() + " or ?vecOfInt[3])";
                pLabel->SetLabel(text);
            }

        }
    }
}

// ----------------------------------------------------------------------------
void Debugger_DAP::ConvertToDAPFriendly(wxString & str)
// ----------------------------------------------------------------------------
{
    if (str.IsEmpty())
    {
        return;
    }

    str = UnixFilename(str);

    while (str.Replace("\\", "/"))
        ;

    while (str.Replace("//", "/"))
        ;

    if ((str.Find(' ') != -1) && (str.GetChar(0) != '"'))
    {
        str = "\"" + str + "\"";
    }
}

// ----------------------------------------------------------------------------
void Debugger_DAP::ConvertToDAPDirectory(wxString & str, wxString base, bool relative)
// ----------------------------------------------------------------------------
{
    if (str.IsEmpty())
    {
        return;
    }

    ConvertToDAPFriendly(str);
    StripQuotes(str);

    if (!base.IsEmpty())
    {
        ConvertToDAPFriendly(base);
        StripQuotes(base);
    }

    if (platform::windows)
    {
        int  ColonLocation   = str.Find(':');
        bool convert_path_83 = false;

        if (ColonLocation != wxNOT_FOUND)
        {
            convert_path_83 = true;
        }
        else
        {
            if (!base.IsEmpty() && str.GetChar(0) != '/')
            {
                if (base.GetChar(base.Length()) == '/')
                {
                    base = base.Mid(0, base.Length() - 2);
                }

                while (!str.IsEmpty())
                {
                    base += "/" + str.BeforeFirst('/');

                    if (str.Find('/') != wxNOT_FOUND)
                    {
                        str = str.AfterFirst('/');
                    }
                    else
                    {
                        str.Clear();
                    }
                }

                convert_path_83 = true;
            }
        }

        // If can, get 8.3 name for path (Windows only)
        if (convert_path_83 && str.Contains(' ')) // only if has spaces
        {
            wxFileName fn(str); // might contain a file name, too
            wxString path_83 = fn.GetShortPath();

            if (!path_83.IsEmpty())
            {
                str = path_83; // construct filename again
            }
        }

        if (ColonLocation == wxNOT_FOUND || base.IsEmpty())
        {
            relative = false; // Can't do it
        }
    }
    else
    {
        if ((str.GetChar(0) != '/' && str.GetChar(0) != '~') || base.IsEmpty())
        {
            relative = false;
        }
    }

    if (relative)
    {
        if (platform::windows)
        {
            if (str.Find(':') != wxNOT_FOUND)
            {
                str = str.Mid(str.Find(':') + 2, str.Length());
            }

            if (base.Find(':') != wxNOT_FOUND)
            {
                base = base.Mid(base.Find(':') + 2, base.Length());
            }
        }
        else
        {
            if (str.GetChar(0) == '/')
            {
                str = str.Mid(1, str.Length());
            }
            else
            {
                if (str.GetChar(0) == '~')
                {
                    str = str.Mid(2, str.Length());
                }
            }

            if (base.GetChar(0) == '/')
            {
                base = base.Mid(1, base.Length());
            }
            else
            {
                if (base.GetChar(0) == '~')
                {
                    base = base.Mid(2, base.Length());
                }
            }
        }

        while (!base.IsEmpty() && !str.IsEmpty())
        {
            if (str.BeforeFirst('/') == base.BeforeFirst('/'))
            {
                if (str.Find('/') == wxNOT_FOUND)
                {
                    str.Clear();
                }
                else
                {
                    str = str.AfterFirst('/');
                }

                if (base.Find('/') == wxNOT_FOUND)
                {
                    base.Clear();
                }
                else
                {
                    base = base.AfterFirst('/');
                }
            }
            else
            {
                break;
            }
        }

        while (!base.IsEmpty())
        {
            str = "../" + str;

            if (base.Find('/') == wxNOT_FOUND)
            {
                base.Clear();
            }
            else
            {
                base = base.AfterFirst('/');
            }
        }
    }

    ConvertToDAPFriendly(str);
}


// ----------------------------------------------------------------------------
wxArrayString Debugger_DAP::ParseSearchDirs(cbProject * pProject)
// ----------------------------------------------------------------------------
{
    // NOTE: This is tinyXML as it interacts with the C::B SDK tinyXML code!!!!
    wxArrayString dirs;
    const TiXmlElement * elem = static_cast<const TiXmlElement *>(pProject->GetExtensionsNode());

    if (elem)
    {
        const TiXmlElement * conf = elem->FirstChildElement("debugger");

        if (conf)
        {
            const TiXmlElement * pathsElem = conf->FirstChildElement("search_path");

            while (pathsElem)
            {
                if (pathsElem->Attribute("add"))
                {
                    wxString dir = pathsElem->Attribute("add");

                    if (dirs.Index(dir) == wxNOT_FOUND)
                    {
                        Manager::Get()->GetMacrosManager()->ReplaceEnvVars(dir); // apply env vars
                        ConvertToDAPDirectory(dir, "", false);
                        dirs.Add(dir);
                    }
                }

                pathsElem = pathsElem->NextSiblingElement("search_path");
            }
        }
    }

    return dirs;
}

//TiXmlElement* Debugger_DAP::GetElementForSaving(cbProject &project, const char *elementsToClear)
//{
//    // NOTE: This is tinyXML as it interacts wtih teh C::B SDK tinyXML code!!!!
//
//    TiXmlElement *elem = static_cast<TiXmlElement*>(project.GetExtensionsNode());
//
//    // since rev4332, the project keeps a copy of the <Extensions> element
//    // and re-uses it when saving the project (so to avoid losing entries in it
//    // if plugins that use that element are not loaded atm).
//    // so, instead of blindly inserting the element, we must first check it's
//    // not already there (and if it is, clear its contents)
//    TiXmlElement* node = elem->FirstChildElement("debugger");
//    if (!node)
//        node = elem->InsertEndChild(TiXmlElement("debugger"))->ToElement();
//
//    for (TiXmlElement* child = node->FirstChildElement(elementsToClear);
//         child;
//         child = node->FirstChildElement(elementsToClear))
//    {
//        node->RemoveChild(child);
//    }
//    return node;
//}
//
//
//void Debugger_DAP::SetSearchDirs(cbProject &project, const wxArrayString &dirs)
//{
//    // NOTE: This is tinyXML as it interacts wtih teh C::B SDK tinyXML code!!!!
//
//    TiXmlElement* node = GetElementForSaving(project, "search_path");
//    if (dirs.GetCount() > 0)
//    {
//        for (size_t i = 0; i < dirs.GetCount(); ++i)
//        {
//            TiXmlElement* path = node->InsertEndChild(TiXmlElement("search_path"))->ToElement();
//            path->SetAttribute("add", cbU2C(dirs[i]));
//        }
//    }
//}

//================================================================================================"
//       ____                       ____  __           __
//      / __/ ___ _  _  __  ___    / __/ / /_  ___ _  / /_  ___
//     _\ \  / _ `/ | |/ / / -_)  _\ \  / __/ / _ `/ / __/ / -_)
//    /___/  \_,_/  |___/  \__/  /___/  \__/  \_,_/  \__/  \__/
//                                                                                                "
//================================================================================================"

// ----------------------------------------------------------------------------
bool Debugger_DAP::SaveStateToFile(cbProject * pProject)
// ----------------------------------------------------------------------------
{
    //There are two types of state we should save:
    //1, breakpoints
    //2, watches
    //Create a file according to the m_pProject
    wxString projectFilename = pProject->GetFilename();

    if (projectFilename.IsEmpty())
    {
        return false;
    }

    //saved file name&extention
    wxFileName fname(projectFilename);
    fname.SetExt("bps");
    tinyxml2::XMLDocument doc;
    // doc.InsertEndChild(tinyxml2::XMLDeclaration("1.0", "UTF-8", "yes"));
    tinyxml2::XMLNode * rootnode = doc.InsertEndChild(doc.NewElement(XML_CFG_ROOT_TAG));

    if (!rootnode)
    {
        return false;
    }

    // ********************  Save debugger name ********************
    wxString compilerID = pProject->GetCompilerID();
    int compilerIdx = CompilerFactory::GetCompilerIndex(compilerID);
    Compiler * pCompiler = CompilerFactory::GetCompiler(compilerIdx);
    const CompilerPrograms & pCompilerProgsp = pCompiler->GetPrograms();
    tinyxml2::XMLNode * pCompilerNode = rootnode->InsertEndChild(doc.NewElement("CompilerInfo"));
    dbg_DAP::AddChildNode(pCompilerNode, "CompilerName", pCompiler->GetName());
    // dbg_DAP::AddChildNode(pCompilerNode, "C_Compiler", pCompilerProgsp.C);
    // dbg_DAP::AddChildNode(pCompilerNode, "CPP_Compiler",  pCompilerProgsp.CPP);
    // dbg_DAP::AddChildNode(pCompilerNode, "DynamicLinker_LD",  pCompilerProgsp.LD);
    // dbg_DAP::AddChildNode(pCompilerNode, "StaticLinker_LIB",  pCompilerProgsp.LIB);
    // dbg_DAP::AddChildNode(pCompilerNode, "Make",  pCompilerProgsp.MAKE);
    dbg_DAP::AddChildNode(pCompilerNode, "DBGconfig",  pCompilerProgsp.DBGconfig);
    // ******************** Save breakpoints ********************
    pDAPBreakpoints->SaveStateToFile(pProject);
    // ********************  Save Watches and Memory Range Watches ********************
    pDAPWatches->SaveStateToFile(pProject);
    // ********************  Save XML to disk ********************
    return doc.SaveFile(cbU2C(fname.GetFullPath()), false);
}

// ----------------------------------------------------------------------------
bool Debugger_DAP::LoadStateFromFile(cbProject * pProject)
// ----------------------------------------------------------------------------
{
    wxString projectFilename = pProject->GetFilename();

    if (projectFilename.IsEmpty())
    {
        return false;
    }

    wxFileName fname(projectFilename);
    fname.SetExt("bps");

    if (!fname.FileExists())
    {
        return false;
    }

    //Open XML file
    tinyxml2::XMLDocument doc;
    tinyxml2::XMLError eResult = doc.LoadFile(cbU2C(fname.GetFullPath()));

    if (eResult != tinyxml2::XMLError::XML_SUCCESS)
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("Could not open the file '\%s\" due to the error: %s"), fname.GetFullPath(), doc.ErrorIDToName(eResult)), dbg_DAP::LogPaneLogger::LineType::Error);
        return false;
    }

    tinyxml2::XMLElement * root = doc.FirstChildElement(XML_CFG_ROOT_TAG);

    if (!root)
    {
        return false;
    }

    // ******************** Load breakpoints ********************
    pDAPBreakpoints->LoadStateFromFile(pProject);
    // ********************  Load Watches and Memory Range Watches ********************
    pDAPWatches->LoadStateFromFile(pProject);
    // ******************** Finished Load ********************
    return true;
}

// "======================================================================================================================="
// "                     ____       _      ____        _____  __     __  _____   _   _   _____   ____                      "
// "                    |  _ \     / \    |  _ \      | ____| \ \   / / | ____| | \ | | |_   _| / ___|                     "
// "                    | | | |   / _ \   | |_) |     |  _|    \ \ / /  |  _|   |  \| |   | |   \___ \                     "
// "                    | |_| |  / ___ \  |  __/      | |___    \ V /   | |___  | |\  |   | |    ___) |                    "
// "                    |____/  /_/   \_\ |_|         |_____|    \_/    |_____| |_| \_|   |_|   |____/                     "
// "                                                                                                                       "
// "     _____   _   _   _   _    ____   _____   ___    ___    _   _   ____      ____    _____      _      ____    _____   "
// "    |  ___| | | | | | \ | |  / ___| |_   _| |_ _|  / _ \  | \ | | / ___|    / ___|  |_   _|    / \    |  _ \  |_   _|  "
// "    | |_    | | | | |  \| | | |       | |    | |  | | | | |  \| | \___ \    \___ \    | |     / _ \   | |_) |   | |    "
// "    |  _|   | |_| | | |\  | | |___    | |    | |  | |_| | | |\  |  ___) |    ___) |   | |    / ___ \  |  _ <    | |    "
// "    |_|      \___/  |_| \_|  \____|   |_|   |___|  \___/  |_| \_| |____/    |____/    |_|   /_/   \_\ |_| \_\   |_|    "
// "                                                                                                                       "
// "======================================================================================================================="

// ----------------------------------------------------------------------------
void Debugger_DAP::OnLaunchResponse(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received response"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    // Check that the debugee was started successfully
    dap::LaunchResponse * resp = event.GetDapResponse()->As<dap::LaunchResponse>();

    if (resp)
    {
        if (resp->success)
        {
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Good Launch Response"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
        }
        else
        {
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("Bad Response: %s"), resp->message), dbg_DAP::LogPaneLogger::LineType::Error);
            // launch failed!
            wxString errorMsg = GetDapErrorMessage(event);
            if (errorMsg.empty()) errorMsg = _T("undefined");
            wxMessageBox("Failed to launch debuggee: " + errorMsg, "DAP", wxICON_ERROR | wxOK | wxOK_DEFAULT | wxCENTRE);
            // Reset plugin back to default state!!!!
            DAPDebuggerResetData(dbg_DAP::ResetDataType::ResetData_Normal);
        }
    }
}
// ----------------------------------------------------------------------------
wxString Debugger_DAP::GetDapErrorMessage(DAPEvent& event) // (ph 26/08/11)
// ----------------------------------------------------------------------------
{
    if (event.GetString().IsEmpty()) return wxString();
    else return event.GetString();
}

/// DAP server responded to our `initialize` request
// ----------------------------------------------------------------------------
void Debugger_DAP::OnInitializedEvent(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    // got initialized event, place breakpoints and continue
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    pDAPBreakpoints->OnInitializedEvent(event);
    pDAPWatches->OnInitializedEvent(event);

    // Send the users Debugger Initialize conmnands from the Setting>Debugger dialog // (ph 26/12/24)
    dbg_DAP::DebuggerConfiguration& active_config = GetActiveConfigEx();
    wxString initCmdsStr = active_config.GetInitialCommands();
    wxArrayString commands = GetArrayFromString(initCmdsStr,"\n");
    for (unsigned ii = 0; ii < commands.GetCount(); ++ii)
        DoSendCommand(commands[ii]);

    // Send the user debug disassembly flavor   // (ph 26/12/25)
    wxString setFlavorCmd = GetActiveConfigEx().GetDisassemblyFlavorCommand();
    DoSendCommand(setFlavorCmd);

    // Let DAP server know that we have completed the configuration required
    m_dapClient.ConfigurationDone();
}
// ------------------------------------------------------------------
void Debugger_DAP::DoSendCommand(const wxString& cmd)   // (ph 26/12/24))
// ------------------------------------------------------------------
{
    wxString line = cmd;
    line.Trim(true).Trim(false);
    if (line.IsEmpty() || line.StartsWith("#"))
        return;

    // gdbmi escapes newlines and quotes for MI. DAP carries the text in a JSON
    // string, so the Json layer does the escaping: send the raw command.
    // The backtick makes lldb-dap run it as an LLDB command, not an expression.
    wxString replCmd = "`" + line;

    // No frame yet (the process has not stopped), so pass -1.
    m_dapClient.EvaluateExpression(
        replCmd, -1, dap::EvaluateContext::REPL,   // confirm the enum name
        [this, line](bool ok, const wxString& result, const wxString&, int)
        {
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__,
                wxString::Format("init cmd '%s' %s %s", line, ok ? "ok:" : "FAILED:", result),
                ok ? dbg_DAP::LogPaneLogger::LineType::UserDisplay
                   : dbg_DAP::LogPaneLogger::LineType::Error);
        });
}

#define SHOW_RESPONSE_DATA(msg, OptType, variable)                              \
    if (!OptType.IsNull())                                          \
    {                                                               \
        m_pLogger->LogDAPMsgType("", -1,                            \
                                 wxString::Format(msg, OptType.As<bool>() ?"True":"False"),  \
                                 dbg_DAP::LogPaneLogger::LineType::UserDisplay);             \
        variable =  OptType.As<bool>();                             \
    }

/// DAP server sent `initialize` reponse to our `initialize` message
// ----------------------------------------------------------------------------
void Debugger_DAP::OnInitializeResponse(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    pDAPBreakpoints->OnInitializeResponse(event);
    dap::InitializeResponse* response_data = event.GetDapResponse()->As<dap::InitializeResponse>();

    if (response_data)
    {
        if (response_data->success)
        {
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Got OnInitialize Response"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
            SHOW_RESPONSE_DATA(_("supportsBreakpointLocationsRequest: %s"), response_data->capabilities.supportsBreakpointLocationsRequest, supportsBreakpointLocationsRequest);
            SHOW_RESPONSE_DATA(_("supportsCancelRequest: %s"), response_data->capabilities.supportsCancelRequest, supportsCancelRequest);
            SHOW_RESPONSE_DATA(_("supportsClipboardContext: %s"), response_data->capabilities.supportsClipboardContext, supportsClipboardContext);
            SHOW_RESPONSE_DATA(_("supportsCompletionsRequest: %s"), response_data->capabilities.supportsCompletionsRequest, supportsCompletionsRequest);
            SHOW_RESPONSE_DATA(_("supportsConditionalBreakpoints: %s"), response_data->capabilities.supportsConditionalBreakpoints, supportsConditionalBreakpoints);
            SHOW_RESPONSE_DATA(_("supportsConfigurationDoneRequest: %s"), response_data->capabilities.supportsConfigurationDoneRequest, supportsConfigurationDoneRequest);
            SHOW_RESPONSE_DATA(_("supportsDataBreakpoints: %s"), response_data->capabilities.supportsDataBreakpoints, supportsDataBreakpoints);
            SHOW_RESPONSE_DATA(_("supportsDelayedStackTraceLoading: %s"), response_data->capabilities.supportsDelayedStackTraceLoading, supportsDelayedStackTraceLoading);
            SHOW_RESPONSE_DATA(_("supportsEvaluateForHovers: %s"), response_data->capabilities.supportsEvaluateForHovers, supportsEvaluateForHovers);
            SHOW_RESPONSE_DATA(_("supportsExceptionFilterOptions: %s"), response_data->capabilities.supportsExceptionFilterOptions, supportsExceptionFilterOptions);
            SHOW_RESPONSE_DATA(_("supportsExceptionInfoRequest: %s"), response_data->capabilities.supportsExceptionInfoRequest, supportsExceptionInfoRequest);
            SHOW_RESPONSE_DATA(_("supportsExceptionOptions: %s"), response_data->capabilities.supportsExceptionOptions, supportsExceptionOptions);
            SHOW_RESPONSE_DATA(_("supportsFunctionBreakpoints: %s"), response_data->capabilities.supportsFunctionBreakpoints, supportsFunctionBreakpoints);
            SHOW_RESPONSE_DATA(_("supportsGotoTargetsRequest: %s"), response_data->capabilities.supportsGotoTargetsRequest, supportsGotoTargetsRequest);
            SHOW_RESPONSE_DATA(_("supportsHitConditionalBreakpoints: %s"), response_data->capabilities.supportsHitConditionalBreakpoints, supportsHitConditionalBreakpoints);
            SHOW_RESPONSE_DATA(_("supportsInstructionBreakpoints: %s"), response_data->capabilities.supportsInstructionBreakpoints, supportsInstructionBreakpoints);
            SHOW_RESPONSE_DATA(_("supportsLoadedSourcesRequest: %s"), response_data->capabilities.supportsLoadedSourcesRequest, supportsLoadedSourcesRequest);
            SHOW_RESPONSE_DATA(_("supportsLogPoints: %s"), response_data->capabilities.supportsLogPoints, supportsLogPoints);
            SHOW_RESPONSE_DATA(_("supportsModulesRequest: %s"), response_data->capabilities.supportsModulesRequest, supportsModulesRequest);
            //SHOW_RESPONSE_DATA(_("supportsProgressReporting: %s"), response_data->capabilities.supportsProgressReporting , supportsProgressReporting);
            SHOW_RESPONSE_DATA(_("supportsRestartFrame: %s"), response_data->capabilities.supportsRestartFrame, supportsRestartFrame);
            SHOW_RESPONSE_DATA(_("supportsRestartRequest: %s"), response_data->capabilities.supportsRestartRequest, supportsRestartRequest);
            //SHOW_RESPONSE_DATA(_("supportsRunInTerminalRequest: %s"), response_data->capabilities.supportsRunInTerminalRequest, supportsRunInTerminalRequest);
            SHOW_RESPONSE_DATA(_("supportsSetExpression: %s"), response_data->capabilities.supportsSetExpression, supportsSetExpression);
            SHOW_RESPONSE_DATA(_("supportsSetVariable: %s"), response_data->capabilities.supportsSetVariable, supportsSetVariable);
            SHOW_RESPONSE_DATA(_("supportsSingleThreadExecutionRequests: %s"), response_data->capabilities.supportsSingleThreadExecutionRequests, supportsSingleThreadExecutionRequests);
            SHOW_RESPONSE_DATA(_("supportsStepBack: %s"), response_data->capabilities.supportsStepBack, supportsStepBack);
            SHOW_RESPONSE_DATA(_("supportsStepInTargetsRequest: %s"), response_data->capabilities.supportsStepInTargetsRequest, supportsStepInTargetsRequest);
            SHOW_RESPONSE_DATA(_("supportsSteppingGranularity: %s"), response_data->capabilities.supportsSteppingGranularity, supportsSteppingGranularity);
            SHOW_RESPONSE_DATA(_("supportsTerminateRequest: %s"), response_data->capabilities.supportsTerminateRequest, supportsTerminateRequest);
            SHOW_RESPONSE_DATA(_("supportsTerminateThreadsRequest: %s"), response_data->capabilities.supportsTerminateThreadsRequest, supportsTerminateThreadsRequest);
            SHOW_RESPONSE_DATA(_("supportSuspendDebuggee: %s"), response_data->capabilities.supportSuspendDebuggee, supportSuspendDebuggee);
            SHOW_RESPONSE_DATA(_("supportsValueFormattingOptions: %s"), response_data->capabilities.supportsValueFormattingOptions, supportsValueFormattingOptions);
            SHOW_RESPONSE_DATA(_("supportsWriteMemoryRequest: %s"), response_data->capabilities.supportsWriteMemoryRequest, supportsWriteMemoryRequest);
            SHOW_RESPONSE_DATA(_("supportsReadMemoryRequest: %s"), response_data->capabilities.supportsReadMemoryRequest, supportsReadMemoryRequest);
            SHOW_RESPONSE_DATA(_("supportTerminateDebuggee: %s"), response_data->capabilities.supportTerminateDebuggee, supportTerminateDebuggee);
            SHOW_RESPONSE_DATA(_("supportsDisassembleRequest: %s"), response_data->capabilities.supportsDisassembleRequest, supportsDisassembleRequest);

            if (!response_data->capabilities.completionTriggerCharacters.IsNull())
            {
                // The set of characters that should trigger completion in a REPL. If not specified, the UI should assume the '.' character.
                vCompletionTriggerCharacters = response_data->capabilities.completionTriggerCharacters.As<std::vector<wxString>>();

                for (std::vector<wxString>::iterator it = vCompletionTriggerCharacters.begin(); it != vCompletionTriggerCharacters.end(); ++it)
                {
                    m_pLogger->LogDAPMsgType("", -1, wxString::Format(_("completionTriggerCharacters - %s"), *it), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
                }
            }

            if (!response_data->capabilities.additionalModuleColumns.IsNull())
            {
                // The set of additional module information exposed by the debug adapter.
                vAdditionalModuleColumns = response_data->capabilities.additionalModuleColumns.As<std::vector<dap::ColumnDescriptor>>();
                m_pLogger->LogDAPMsgType("", -1, wxString::Format(_("additionalModuleColumns - future display data ")), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
            }

            if (not m_pid_attached) //(ph 2025/01/23)
            {
                // When debuggerDap is used to run/debug debuggerDap we need the CodeBlocks BasePath,
                // not the debuggerDap project BasePath, else CodeBlocks.exe fails.
                wxString exeBasePath = m_pProject ? m_pProject->GetBasePath() : wxString(); //(ph 2025/01/23)
                wxFileName fnCmdPath = m_DAP_DebuggeeStartCMD[0];
                //cbMessageBox(m_DAP_DebuggeeStartCMD[0], "m_Dap_DebuggerStartCmd/OnInitializeResponse(");
                if (not wxFileExists(exeBasePath + wxFILE_SEP_PATH + fnCmdPath.GetFullName()))
                {
                    //exePath.Normalize(wxPATH_NORM_DOTS | wxPATH_NORM_ABSOLUTE);
                    //m_DAP_DebuggeeStartCMD[0] = exePath.GetFullPath();
                    exeBasePath = fnCmdPath.GetPath();
                }
                wxString msg; //(ph 2024/06/09) // **Debugging**
                for (size_t ii = 0; ii<m_DAP_DebuggeeStartCMD.size(); ++ii)
                {
                    msg << m_DAP_DebuggeeStartCMD[ii] << "\n";
                }
                msg << "\nBasePath: " << UnixFilename(exeBasePath);
                msg.Prepend("OnInitializeResponse::Launch ");
                Manager::Get()->GetLogManager()->DebugLog(msg);

                wxSetWorkingDirectory(exeBasePath);

                // pass the original environment to be used by the debuggee
                dap::Environment debuggeeEnv; // (ph 2026/08/15)

                const auto pathIt = m_debuggeeEnv.find("PATH");
                if (pathIt != m_debuggeeEnv.end())
                {
                    debuggeeEnv.vars["PATH"] = pathIt->second;
                }

                m_dapClient.Launch(std::move(m_DAP_DebuggeeStartCMD),
                   UnixFilename(exeBasePath),
                   debuggeeEnv);

                Debugger_State::AddState(Debugger_State::eDAPState::Running); //(ph 2024/06/06)
            }//end if (not m_pid_to_attach) //(ph 2025/01/23)

        }//end if (response_data->success)
        else
        {
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Got BAD OnInitialize Response"), dbg_DAP::LogPaneLogger::LineType::Error);
        }
    }
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnConfigurationDoneResponse(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received response"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);

    dap::ConfigurationDoneResponse * resp = event.GetDapResponse()->As<dap::ConfigurationDoneResponse>();

    if (resp)
    {
        if (resp->success)
        {
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Good ConfigurationDone Response"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
        }
        else
        {
            wxString errMsg = GetDapErrorMessage(event);
            if (errMsg.empty()) errMsg = _T("undefined");
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("ConfigurationDone Failed: %s"), errMsg), dbg_DAP::LogPaneLogger::LineType::Error);
            wxMessageBox(_("Failed to launch debugger: ") + errMsg, _("DAP"), wxICON_ERROR | wxOK | wxOK_DEFAULT | wxCENTRE);

            DAPDebuggerResetData(dbg_DAP::ResetDataType::ResetData_Normal);
        }
    }
}

/// DAP server stopped. This can happen for multiple reasons:
/// - exception
/// - breakpoint hit
/// - step (user previously issued `Next` command)
// ----------------------------------------------------------------------------
void Debugger_DAP::OnStopped(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    Debugger_State::AddState(Debugger_State::eDAPState::Stopped); //(ph 2024/06/06)
    // got stopped event
    dap::StoppedEvent* stopped_data = event.GetDapEvent()->As<dap::StoppedEvent>();

    //(ph 2026/01/24)
    if (m_steppingIntoInstruction)
    {
        m_steppingIntoInstruction = false;
        cbDisassemblyDlg * pDialogDisassembly = Manager::Get()->GetDebuggerManager()->GetDisassemblyDialog();
        if (pDialogDisassembly)
        {
            if (!IsWindowReallyShown(pDialogDisassembly->GetWindow()))
            {
                CodeBlocksDockEvent evt(cbEVT_SHOW_DOCK_WINDOW);
                evt.pWindow = pDialogDisassembly->GetWindow();
                Manager::Get()->ProcessEvent(evt);
            }
        }
    }

    //Clear any previous stack position setting that the user may have set.
    // Esp: switched to or selected a non-active stack position.
    pDAPCallStack->DAPDebuggerResetData(dbg_DAP::ResetDataType::ResetData_All); //(ph 2024/05/31)
    pDAPWatches->DAPDebuggerResetData(dbg_DAP::ResetDataType::ResetData_All); //(ph 2024/05/31)

    if (stopped_data)
    {
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("text: %s"),  stopped_data->text), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("description: %s"),  stopped_data->description), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("All threads stopped: %s"),  stopped_data->allThreadsStopped ? "True" : "False"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("Stopped thread ID: %d (active thread ID: %d)"), stopped_data->threadId, m_dapClient.GetActiveThreadId()), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
        if (
            (stopped_data->reason.IsSameAs("breakpoint")) ||
            (stopped_data->reason.IsSameAs("step")) ||
            (stopped_data->reason.IsSameAs("goto"))
            )
        {
            /* reason:
            * Values: 'step', 'breakpoint', 'goto',
            */
            if (stopped_data->description.empty())
                stopped_data->description = stopped_data->text; //(ph 2025/01/27)
            pDAPBreakpoints->OnProcessBreakpointData(stopped_data->description);
        }
        else
        {
            if (stopped_data->reason.IsSameAs("exception"))
            {
                /* reason:
                * Values: 'exception',
                */
                m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("Stopped reason: %s"), stopped_data->reason), dbg_DAP::LogPaneLogger::LineType::Error);
            }
            else
            {
                /* reason:
                * Values: 'pause', 'entry', 'function breakpoint', 'data breakpoint', etc
                */
                if (stopped_data->reason.empty())
                    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("Stopped reason: %s not provided"), stopped_data->reason), dbg_DAP::LogPaneLogger::LineType::Error);
                else
                    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("Stopped reason: %s not supported"), stopped_data->reason), dbg_DAP::LogPaneLogger::LineType::Error);
            }

            m_dapClient.GetFrames();
            m_dapClient.GetThreads(); //(ph 2024/06/16)
        }
    }

    MarkAsStopped();
}

/// Received a response to `GetFrames()` call
// ----------------------------------------------------------------------------
void Debugger_DAP::OnScopes(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    // Scopes will ask for variables
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    pDAPWatches->OnScopes(event);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnVariables(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    // m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    pDAPWatches->OnVariables(event);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnStackTrace(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    // Received a response to `GetFrames()` call

    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    pDAPCallStack->OnStackTrace(event);
    dap::StackTraceResponse* stack_trace_data = event.GetDapResponse()->As<dap::StackTraceResponse>();

    if (stack_trace_data)
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received stack trace event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
        bool bFileFound = false;

        for (const auto & stack : stack_trace_data->stackFrames)
        {
            #ifdef DAP_DEBUG_ENABLE
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__,
                                     __LINE__,
                                     wxString::Format(_("Stack: ID 0x%X , Name: %s , File: %s  %d instnPtr:%s"),
                                                      stack.id,
                                                      stack.name,
                                                      stack.source.path.IsEmpty() ? stack.source.name : stack.source.path,
                                                      stack.line,
                                                      stack.instructionPointerReference
                                                     ),
                                     dbg_DAP::LogPaneLogger::LineType::UserDisplay);
            #endif
            wxString sFileName = stack.source.path;

            if ((not sFileName.IsEmpty()) && (not bFileFound))
            {
                wxFileName fnFileName(sFileName);

                if (fnFileName.Exists())
                {
                    bFileFound = true;
                    int lineNumber = stack.line;
                    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("SyncEditor: %s %d"), sFileName, lineNumber), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
                    SyncEditor(sFileName, lineNumber, true);
                    // request the scopes for the first stack
                    m_dapClient.GetScopes(stack.id);
                    // Refresh the user watches
                    DoWatches(pDAPCallStack);

                }
            }
        }//endfor (const auto & stack : stack_trace_data->stackFrames)

    }//endif (stack_trace_data)
}

/// Debuggee process exited, print the exit code
// ----------------------------------------------------------------------------
void Debugger_DAP::OnExited(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("Debuggee exited. Exit code: %d"), event.GetDapEvent()->As<dap::ExitedEvent>()->exitCode));
    //-Debugger_State::AddState(Debugger_State::eDAPState::NotConnected); //(ph 2024/06/06)
    Debugger_State::RemoveState(Debugger_State::eDAPState::Connected); //(ph 2024/06/06)
}

/// Debug session terminated
// ----------------------------------------------------------------------------
void Debugger_DAP::OnTerminated(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    wxUnusedVar(event);
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event for debugger terminated!"), dbg_DAP::LogPaneLogger::LineType::Warning);
    // Reset the client and data
    DAPDebuggerResetData(dbg_DAP::ResetDataType::ResetData_Normal);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnOutput(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    dap::OutputEvent * output_data = event.GetDapEvent()->As<dap::OutputEvent>();

    if (output_data)
    {
        wxString msg(output_data->output);
        msg.Replace("\r\n", "");
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format("%s - %s", output_data->category, msg), dbg_DAP::LogPaneLogger::LineType::UserDisplay);

        if (m_pTerminalMgr)
        {
            // The output category. If not specified, 'console' is assumed.
            // Values: 'console', 'stdout', 'stderr', 'telemetry', etc.
            m_pTerminalMgr->AppendString(output_data->output);
        }
    }
    else
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    }
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnBreakpointLocations(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    dap::BreakpointLocationsResponse* d = event.GetDapResponse()->As<dap::BreakpointLocationsResponse>();

    if (d)
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("==> Breakpoints:\n"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);

        for (const auto & bp : d->breakpoints)
        {
            m_pLogger->LogDAPMsgType(
                __PRETTY_FUNCTION__, __LINE__,
                (d->filepath << ":" << bp.line), dbg_DAP::LogPaneLogger::LineType::UserDisplay
            );
        }
    }
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnConnectionError(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("OnConnectionError!")), dbg_DAP::LogPaneLogger::LineType::Error);
    if (not IsRunning()) return; //(ph 2024/06/15)
    wxMessageBox(_("Lost connection to dap server"));
    event.Skip();
    DAPDebuggerResetData(dbg_DAP::ResetDataType::ResetData_Normal);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnBreakpointDataSet(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    //m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received response"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    pDAPBreakpoints->OnBreakpointDataSet(event);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnBreakpointFunctionSet(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received response"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    dap::SetBreakpointsResponse * resp = event.GetDapResponse()->As<dap::SetBreakpointsResponse>();

    if (resp)
    {
        if (resp->success)
        {
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Got OnBreakpointFunctionSet event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
        }
        else
        {
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Got BAD OnBreakpointFunctionSet Response"), dbg_DAP::LogPaneLogger::LineType::Error);
        }
    }
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnDapLog(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, event.GetString(), dbg_DAP::LogPaneLogger::LineType::Debug);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnDapModuleEvent(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    // m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    dap::ModuleEvent * event_data = event.GetDapEvent()->As<dap::ModuleEvent>();

    if (event_data)
    {
        //wxString log_entry;
        //log_entry << event_data->module.id << ": " << event_data->module.name << " " << event_data->module.symbolStatus << event_data->module.version << " " << event_data->module.path;
        //m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, log_entry, dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    }
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnRunInTerminalRequest(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Handling `OnRunInTerminalRequest` event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    auto request = event.GetDapRequest()->As<dap::RunInTerminalRequest>();

    if (!request)
    {
        return;
    }

    wxString command;

    for (const wxString & cmd : request->arguments.args)
    {
        command << cmd << " ";
    }

    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("Starting process: %s"), command), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
#if 1
    wxString consoleTty;
    int m_DAPTerminalProcessID = RunNixConsole(consoleTty);
#else
    m_DAPTerminalProcess = dap::ExecuteProcess(command);
#endif
    dap::RunInTerminalResponse response = m_dapClient.MakeRequest<dap::RunInTerminalResponse>();
    response.request_seq = request->seq;

    //    if (!m_DAPTerminalProcess)
    if (m_DAPTerminalProcessID == 0)
    {
        response.success = false;
        //        response.processId = m_DAPTerminalProcessID;
    }
    else
    {
        response.success = true;
        //        response.processId = m_DAPTerminalProcess->GetProcessId();
    }

    response.processId = m_DAPTerminalProcessID;
    m_dapClient.SendResponse(response);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnThreadsResponse(DAPEvent & event) //(ph 2024/06/15)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);

    // Refresh the threads array container
    pDAPCallStack->SetCurrentThreadID(m_dapClient.GetActiveThreadId());
    pDAPCallStack->OnThreadsResponse(event);    //(ph 2024/06/16)

}
// ----------------------------------------------------------------------------
void Debugger_DAP::OnDisassembleResponse(DAPEvent & event) //(ph 2024/08/26)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);

    // Refresh the disassemble array container
    //dap::Response* = event.GetDapResponse();
    dap::DisassembleResponse* pDisassemData = event.GetDapResponse()->As<dap::DisassembleResponse>();
    if (pDisassemData->success)
    {
        cbDisassemblyDlg* pDlg = Manager::Get()->GetDebuggerManager()->GetDisassemblyDialog();
        ConfigManager* pCfgMgr = Manager::Get()->GetConfigManager(wxT("debugger_common"));
        bool mixedMode = pCfgMgr->ReadBool(wxT("/common/disassembly/mixed_mode"), false);

        int activeStackFrame = pDAPCallStack->GetActiveStackFrame();
        if (activeStackFrame < 0) return; //(ph 2025/01/26)

        cbStackFrame::ConstPointer pStackFrame = pDAPCallStack->GetStackFrame(activeStackFrame);
        pDlg->Clear(*pStackFrame);

        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received disassemble event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
        for (const auto& disasm : pDisassemData->disassembleInfo)
        {
            #ifdef DAP_DEBUG_ENABLE
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__,
                                     __LINE__,
                                     wxString::Format(_("disassembleInfo: ip %s , colume: %d , instrn: %s  bytes %s \
                                                        name %s, line %d" ),
                                                      disasm.address,
                                                      disasm.column ? disasm.column: -1,
                                                      disasm.instruction,
                                                      disasm.instructionBytes,
                                                      disasm.name,
                                                      disasm.line
                                                     ),
                                     dbg_DAP::LogPaneLogger::LineType::UserDisplay);
            #endif
            if (mixedMode and (disasm.line > 0))
            {
                long int lineno = disasm.line-1;
                wxString path = disasm.path;
                // Get the cb editor containing this path
                cbEditor* pEditor = Manager::Get()->GetEditorManager()->IsBuiltinOpen(path);
                cbStyledTextCtrl* pControl = pEditor ? pEditor->GetControl() : nullptr;
                // Get the source line of path at lineno
                wxString srcString;
                if (pControl)
                {
                    srcString = pControl->GetLine(lineno);
                    if (srcString.EndsWith("\n"))
                        srcString.RemoveLast(1);
                    if (srcString.EndsWith("\r"))
                        srcString.RemoveLast(1);
                    pDlg->AddSourceLine(lineno, srcString);
                }
            }

            //wxString lineStr = wxString::Format("%d", disasm.line);
            pDlg->AddAssemblerLine(dbg_DAP::HexStrToBinary(disasm.address), disasm.instruction);
        }//endfor

    }//endif success
}//end OnDisassembleResponse
// ----------------------------------------------------------------------------
void Debugger_DAP::OnGotoResponse(cb_unused DAPEvent & event) //(ph 2024/11/08)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);

}//end OnGtoResponse
// ----------------------------------------------------------------------------
void Debugger_DAP::OnGotoTargetsResponse(DAPEvent & event) //(ph 2024/11/12)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);

    // Refresh the disassemble array container
    dap::GotoTargetsResponse* pGotoTargetsData = event.GetDapResponse()->As<dap::GotoTargetsResponse>();
    // **Debugging**
    //- wxString protomsg = pGotoTargetsData->ToString();

    if (pGotoTargetsData->success)
    {
        int activeStackFrame = pDAPCallStack->GetActiveStackFrame();
        if (activeStackFrame < 0) return; //(ph 2025/01/26)
        cbStackFrame::ConstPointer pStackFrame = pDAPCallStack->GetStackFrame(activeStackFrame);

        for (const auto& target : pGotoTargetsData->gotoTargetsInfo)
        {
            #ifdef DAP_DEBUG_ENABLE
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__,
                                     __LINE__,
                                     wxString::Format(_("gotoTargetsInfo: id %d , label: %s , line: %d"
                                                    // The rest of the info is missing in the response
                                                    // column %d, endLine %d, endColumn %d"
                                                    ),
                                                      target.id,
                                                      target.label,
                                                      target.line
                                                     ),
                                     dbg_DAP::LogPaneLogger::LineType::UserDisplay);
            #endif
            if (target.line > 0)
            {
                // Issue the GotoRequest
                int threadId = m_dapClient.GetActiveThreadId();
                if (threadId > wxNOT_FOUND)
                    m_dapClient.Goto(threadId,target.id);

                break;
            }

        }//endfor

        /*
        */

    }//endif success

}//end OnGtoResponse
// ----------------------------------------------------------------------------
void Debugger_DAP::OnStopOnEntryEvent(cb_unused DAPEvent & event)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnProcessEvent(cb_unused DAPEvent & event)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnBreakpointEvent(cb_unused DAPEvent & event)
// ----------------------------------------------------------------------------
{
    // Breakpoint response when DAP sets a breakpoint
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnContinuedEvent(cb_unused DAPEvent & event)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    if (IsStopped() and IsRunning())
        ClearActiveMarkFromAllEditors(); // (ph 25/04/05)
}

// ----------------------------------------------------------------------------
void Debugger_DAP::OnDebugPYWaitingForServerEvent(cb_unused DAPEvent & event)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
}

// "==================================================================================================================="
//       ___  ___   ___    ____              __        ____        __
//      / _ \/ _ | / _ \  / __/  _____ ___  / /____   / __/__  ___/ /
//     / // / __ |/ ___/ / _/| |/ / -_) _ \/ __(_-<  / _// _ \/ _  /
//    /____/_/ |_/_/    /___/|___/\__/_//_/\__/___/ /___/_//_/\_,_/
//
// "==================================================================================================================="


// Windows: C:\msys64\mingw64\bin\lldb-vscode.exe -port 12345
// Linux:  /usr/bin/lldb-vscode-14 -port 12345
// MACOS:: /usr/local/opt/llvm/bin/lldb-vscode -port 12345
// --personality=debuging --multiple-instance

// (ph 26/10/22) AI
// ----------------------------------------------------------------------------
void Debugger_DAP::OnReadMemoryResponse(DAPEvent& event)
// ----------------------------------------------------------------------------
{
    if (!event.GetDapResponse())
    {
        Manager::Get()->GetLogManager()->DebugLogError(
            wxT("readMemory returned no response object."));
        return;
    }

    dap::ReadMemoryResponse* resp =
        event.GetDapResponse()->As<dap::ReadMemoryResponse>();

    if (!resp)
    {
        Manager::Get()->GetLogManager()->DebugLogError(
            wxT("Unable to interpret the readMemory response."));
        return;
    }

    // The DAP library (dap.cpp) returns -1 when this optional integer is unavailable.
    // Interpret that sentinel as zero without modifying the response object.
    const int unreadableBytes =
        (resp->unreadableBytes == -1) ? 0 : resp->unreadableBytes;

    wxString error;
    wxString notice;
    wxString dialogAddress;
    std::vector<uint8_t> bytes;

    if (!resp->success)
    {
        error = resp->message;

        if (error.empty())
            error = wxT("The readMemory request failed.");
    }
    else if (unreadableBytes < 0)
    {
        error = wxT("readMemory returned an invalid negative unreadableBytes value.");
    }
    else if (!dbg_DAP::DecodeDAPMemoryData(resp->data, bytes, error))
    {
        // DecodeDAPMemoryData() supplied the error message.
    }
    else
    {
        if (!bytes.empty())
        {
            wxString addressText = resp->address;
            addressText.Trim(true);
            addressText.Trim(false);

            unsigned long long startAddress = 0;
            bool validAddress = false;

            if (addressText.Lower().StartsWith(wxT("0x")))
            {
                validAddress = addressText.Mid(2).ToULongLong(
                    &startAddress, 16);
            }
            else
            {
                validAddress = addressText.ToULongLong(
                    &startAddress, 10);
            }

            if (!validAddress)
            {
                error =
                    wxT("readMemory returned an invalid starting address: ");
                error += resp->address;
            }
            else
            {
                dialogAddress = wxString::Format(
                    wxT("0x%llx"), startAddress);
            }
        }

        if (error.empty())
        {
            if (unreadableBytes > 0)
            {
                notice = wxString::Format(
                    wxT("Read %llu byte(s); ")
                    wxT("%d following byte(s) were unreadable."),
                    static_cast<unsigned long long>(bytes.size()),
                    unreadableBytes);
            }
            else if (bytes.empty())
            {
                notice =
                    wxT("The memory request returned no readable bytes.");
            }
        }
    }

    if (!error.empty())
    {
        Manager::Get()->GetLogManager()->DebugLogError(error);
    }

    cbExamineMemoryDlg* pDlg =
        Manager::Get()->GetDebuggerManager()->GetExamineMemoryDialog();

    if (!pDlg)
        return;

    wxWindow* pMemoryWin = pDlg->GetWindow();

    if (!pMemoryWin || !pMemoryWin->IsShownOnScreen())
        return;

    pDlg->Begin();
    pDlg->Clear();

    if (!error.empty())
    {
        pDlg->AddError(error);
        pDlg->End();
        return;
    }

    for (uint8_t value : bytes)
    {
        const wxString hexByte = wxString::Format(
            wxT("%02x"),
            static_cast<unsigned int>(value));

        // AddHexByte() obtains the starting address from the first byte
        // and advances subsequent row addresses internally.
        pDlg->AddHexByte(dialogAddress, hexByte);
    }

    pDlg->End();

    if (!notice.empty())
    {
        if (!bytes.empty())
            notice.Prepend(wxT("\n"));

        pDlg->AddError(notice);
    }
}//end OnReadMemoryResponse

// "==================================================================================================================="
//       ____   ___ __             ____             _
//      / __/__/ (_) /____  ____  / __/__ _____  __(_)______ ___
//     / _// _  / / __/ _ \/ __/ _\ \/ -_) __/ |/ / / __/ -_|_-<
//    /___/\_,_/_/\__/\___/_/   /___/\__/_/  |___/_/\__/\__/___/
//
// "==================================================================================================================="

// ----------------------------------------------------------------------------
void Debugger_DAP::OnEditorOpened(CodeBlocksEvent& event)
// ----------------------------------------------------------------------------
{
    // when an editor opens, look if we have breakpoints for it
    // and notify it...
    // This occurs when the current debugger active stack editor is
    // closed and opened again.  //(ph 2024/11/06)

    EditorBase* ed = event.GetEditor();
    if (ed && ed->IsBuiltinEditor())
    {
        cbEditor *editor = static_cast<cbEditor*>(ed);
        editor->RefreshBreakpointMarkers();

        if (IsRunning())
        {
            wxString filename;
            int line;
            GetCurrentPosition(filename, line);

            wxFileName edFileName(ed->GetFilename());
            edFileName.Normalize(wxPATH_NORM_DOTS | wxPATH_NORM_TILDE | wxPATH_NORM_ABSOLUTE | wxPATH_NORM_LONG | wxPATH_NORM_SHORTCUT);

            wxFileName dbgFileName(filename);
            dbgFileName.Normalize(wxPATH_NORM_DOTS | wxPATH_NORM_TILDE | wxPATH_NORM_ABSOLUTE | wxPATH_NORM_LONG | wxPATH_NORM_SHORTCUT);
            if (dbgFileName.GetFullPath().IsSameAs(edFileName.GetFullPath()) && line != -1)
            {
                editor->SetDebugLine(line - 1);
            }
        }
    }
    event.Skip(); // must do
}
