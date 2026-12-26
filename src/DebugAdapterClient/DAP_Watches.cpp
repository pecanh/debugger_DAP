/*
 * This file is part of the Code::Blocks IDE and licensed under the GNU General Public License, version 3
 * http://www.gnu.org/licenses/gpl-3.0.html
 *
*/

// C++ include files
#include <algorithm>
#include <map> //(ph 2024/08/11)

#include <wx/utils.h>   //(ph 2024/08/24) FindWindowbyName()

// CB include files (not DAP)
#include "cbdebugger_interfaces.h"
#include "cbplugin.h"
#include "cbproject.h"
#include "compilerfactory.h"

// DAP include files
#include "DAP_Watches.h"
#include "DAP_CallStack.h" // (ph 25/04/06)

#include "dlg_SettingsOptions.h"
#include "debugger_logger.h"
#include "DAP_Debugger_State.h"
#include "dlg_WatchEdit.h"
#include "helpers.h"    // (ph 26/10/17)

//XML file root tag for data
static const char * XML_CFG_ROOT_TAG = "Debugger_layout_file";

// constructor
// ----------------------------------------------------------------------------
DBG_DAP_Watches::DBG_DAP_Watches(cbDebuggerPlugin * plugin, dbg_DAP::LogPaneLogger * logger, dap::Client * pDAPClient) :
// ----------------------------------------------------------------------------
    m_plugin(plugin),
    m_pProject(nullptr),
    m_pLogger(logger),
    m_pDAPClient(pDAPClient)
{
    m_pInforRegisters =  new DBG_DAP_InfoRegisters(m_plugin, m_pLogger, wxString());

    // event receivers for OnVariableCheck()
    Bind(wxEVT_MENU,&DBG_DAP_Watches::OnInitTooltipWatchDone, this, DAP_WatchesEventID);
    Bind(wxEVT_MENU,&DBG_DAP_Watches::OnUpdateSymbolEvaluateDone, this, DAP_WatchesEventID);
    Bind(wxEVT_MENU,&DBG_DAP_Watches::OnUpdateSymbolWatchDone, this, DAP_WatchesEventID);
}

// ----------------------------------------------------------------------------
DBG_DAP_Watches::~DBG_DAP_Watches()
// ----------------------------------------------------------------------------
{
    // destructor
}

// ----------------------------------------------------------------------------
void DBG_DAP_Watches::OnAttachReal()
// ----------------------------------------------------------------------------
{
    /// never called
    Manager::Get()->GetLogManager()->DebugLog(wxString::Format("%s %d", __PRETTY_FUNCTION__, __LINE__));

}

// ----------------------------------------------------------------------------
void DBG_DAP_Watches::OnReleaseReal([[maybe_unused]]bool appShutDown)
// ----------------------------------------------------------------------------
{
    // Do not log anything as we are closing
    DAPDebuggerResetData(dbg_DAP::ResetDataType::ResetData_All);
    delete m_pInforRegisters;
}

// ----------------------------------------------------------------------------
dbg_DAP::DebuggerConfiguration & DBG_DAP_Watches::GetActiveConfigEx()
// ----------------------------------------------------------------------------
{
    return static_cast<dbg_DAP::DebuggerConfiguration &>(m_plugin->GetActiveConfig());
}

// ----------------------------------------------------------------------------
void DBG_DAP_Watches::UpdateDebugDialogs([[maybe_unused]]bool bClearAllData)
// ----------------------------------------------------------------------------
{
    cbWatchesDlg * pDialogWatches = Manager::Get()->GetDebuggerManager()->GetWatchesDialog();

    if (pDialogWatches)
    {
        pDialogWatches->RefreshUI();
    }
}
// ----------------------------------------------------------------------------
void DBG_DAP_Watches::SetProject(cbProject * pProject)
// ----------------------------------------------------------------------------
{
    m_pProject = pProject;
}

// "===================================================================================="
// " ____    ____     ___        _   _____    ____   _____       ___      __  _____     "
// " |  _ \  |  _ \   / _ \      | | | ____|  / ___| |_   _|     |_ _|    / / |  ___|   "
// " | |_) | | |_) | | | | |  _  | | |  _|   | |       | |        | |    / /  | |_      "
// " |  __/  |  _ <  | |_| | | |_| | | |___  | |___    | |        | |   / /   |  _|     "
// " |_|     |_| \_\  \___/   \___/  |_____|  \____|   |_|       |___| /_/    |_|       "
// "                                                                                    "
// "===================================================================================="

// ----------------------------------------------------------------------------
void DBG_DAP_Watches::OnProjectOpened(CodeBlocksEvent & event)
// ----------------------------------------------------------------------------
{
    // allow others to catch this
    event.Skip();

    if (GetActiveConfigEx().GetFlag(dbg_DAP::DebuggerConfiguration::PersistDebugElements))
    {
        LoadStateFromFile(event.GetProject());
    }
}

// ----------------------------------------------------------------------------
void DBG_DAP_Watches::CleanupWhenProjectClosed(cbProject* pProject)
// ----------------------------------------------------------------------------
{
    if (GetActiveConfigEx().GetFlag(dbg_DAP::DebuggerConfiguration::PersistDebugElements))
    {
        SaveStateToFile(pProject);
    }

    size_t knt = m_DAP_watches.size();
    // Iterate from bottom to top to avoid invalid watch accesses because
    // RemoveWatch() may or may not remove a watch.
    for (size_t ii = knt; ii-- >0; )
    {
        cb::shared_ptr<dbg_DAP::DAPWatch> watch = m_DAP_watches[ii];

        if (watch->GetProject() == pProject)
        {
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format("Remove watch for \"%s\"", watch->GetSymbol()), dbg_DAP::LogPaneLogger::LineType::Debug);
            cbWatchesDlg* dialog = Manager::Get()->GetDebuggerManager()->GetWatchesDialog();
            dialog->RemoveWatch(watch);  // This call removes the watch from the GUI and debugger
        }
    }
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
void DBG_DAP_Watches::DispatchNextCallback()
// ----------------------------------------------------------------------------
{
    if (not m_CallbackIds.empty()) // (ph 26/10/02)
    {
        wxCommandEvent evtDAPDone(wxEVT_MENU, DAP_WatchesEventID);
        evtDAPDone.SetEventObject(this);
        evtDAPDone.SetString(m_CallbackIds.front());
        m_CallbackIds.pop_front();
        wxPostEvent(this, evtDAPDone);
    }
}
// ----------------------------------------------------------------------------
void DBG_DAP_Watches::CreateStartWatches()
// ----------------------------------------------------------------------------
{
    if (m_DAP_watches.empty())
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__,
                _("No watches"), dbg_DAP::LogPaneLogger::LineType::Debug);
    }

    for (dbg_DAP::DAPWatchesContainer::iterator it = m_DAP_watches.begin(); it != m_DAP_watches.end(); ++it)
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format("Watch clear for symbol %s", (*it)->GetSymbol()), dbg_DAP::LogPaneLogger::LineType::Debug);
        (*it)->Reset();
    }

    if (not m_DAP_watches.empty())
    {
        CodeBlocksEvent event(cbEVT_DEBUGGER_UPDATED);
        event.SetInt(int(cbDebuggerPlugin::DebugWindows::Watches));
        Manager::Get()->ProcessEvent(event);
    }
}

// ----------------------------------------------------------------------------
void DBG_DAP_Watches::UpdateDAPWatches(int updateType)
// ----------------------------------------------------------------------------
{
    // called from OnVariables() after updates to watches

    if ( updateType == cbDebuggerPlugin::DebugWindows::Watches)
    {
        // Update the watch Tooltip if shown on screen // (ph 26/09/25)
        if (m_pValueToolTipWatch and
            (Manager::Get()->GetDebuggerManager()->GetInterfaceFactory()->IsValueTooltipShown()) )
        {
            //logger.Debug(_T("updating tooltip watch"));
            Manager::Get()->GetDebuggerManager()->GetInterfaceFactory()->UpdateValueTooltip();

        }
        else // user watches, not Tooltip watch window
        {
            // watches window must be visible, else ignore the request
            if (not IsWindowReallyShown(Manager::Get()->GetDebuggerManager()->GetWatchesDialog()->GetWindow()))
               return;

            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("updating watches"), dbg_DAP::LogPaneLogger::LineType::Debug);
            CodeBlocksEvent event(cbEVT_DEBUGGER_UPDATED);
            event.SetInt(updateType);
            Manager::Get()->ProcessEvent(event);
        }
    }

    // Update the Disassembly window if shown on screen
    wxWindow* pDisassembly = wxFindWindowByName("Disassembly");
    if (pDisassembly and pDisassembly->IsShownOnScreen())
    {
        m_plugin->RequestUpdate(cbDebuggerPlugin::Disassembly);
    }

    // Update the Memory window if shown on screen //(ph 2024/10/05)
    wxWindow* pMemoryWin = wxFindWindowByName("Memory");
    if (pMemoryWin and pMemoryWin->IsShownOnScreen())
    {
        m_plugin->RequestUpdate(cbDebuggerPlugin::ExamineMemory);
    }
}
// ------------------------------------------------------------------
void DBG_DAP_Watches::RefreshUserWatches(DBG_DAP_CallStack* pDAPCallStack) // (ph 26/12/23)
// ------------------------------------------------------------------
{
    int frame = pDAPCallStack->GetActiveStackFrame();
    if (frame < 0) return;

    auto pStackFrame = pDAPCallStack->GetStackFrame(frame);
    auto pXtn = static_cast<const dbg_DAP::cbStackFrameXtn*>(pStackFrame.get());
    int stackID = pXtn ? pXtn->GetDAPStackId() : 0;

    for (auto& w : m_DAP_watches)
    {
        cb::shared_ptr<dbg_DAP::DAPWatch> pWatch =
            cb::static_pointer_cast<dbg_DAP::DAPWatch>(w);
        wxString symbol = pWatch->GetSymbol();
        wxString watchType; pWatch->GetType(watchType);
        if (watchType.StartsWith(":container")) continue; //skip locals watch container

        m_pDAPClient->EvaluateExpression(symbol, stackID,
            dap::EvaluateContext::WATCH,
            [this, pWatch](bool ok, const wxString& result,
                           const wxString& type, int ref)
            {
                if (ok)
                {
                    wxString oldValue;
                    pWatch->GetValue(oldValue);
                    pWatch->MarkAsChanged(oldValue != result);
                    pWatch->SetValue(result);
                    pWatch->SetType(type);
                    pWatch->SetDAPVariableReference(ref);
                    // If expanded and ref > 0, request children here.
                    if (ref and pWatch->IsExpanded())
                    {
                        pWatch->RemoveChildren();
                        pWatch->SetDAPChildVariableRequestSequence(
                                        m_pDAPClient->GetChildrenVariables(
                                                pWatch->GetDAPVariableReference(),
                                                    dap::EvaluateContext::VARIABLES, 0));
                    }
                }
                else
                {
                    pWatch->SetValue("<cannot evaluate>");
                }
                UpdateDAPWatches(int(cbDebuggerPlugin::DebugWindows::Watches));
            });
    }
}
// ----------------------------------------------------------------------------
cb::shared_ptr<cbWatch> DBG_DAP_Watches::AddWatch(const wxString & symbol, cb_unused bool update)
// ----------------------------------------------------------------------------
{
    // Invoked from the cb debugger menu handler

    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format("Add watch for \"%s\"", symbol), dbg_DAP::LogPaneLogger::LineType::Debug);

    // **Debugging**
    //size_t knt = m_DAP_watches.size();
    //Manager::Get()->GetLogManager()->DebugLog(
    //                wxString::Format("Watches Count %zu", knt));

    cb::shared_ptr<dbg_DAP::DAPWatch> watch(new dbg_DAP::DAPWatch(m_pProject, m_pLogger, symbol, false));
    // check scope variables for symbol
    for (const dap::Variable& var : m_stackdapvariables)
    {
        if (symbol.IsSameAs(var.name))
        {
          #ifdef DAP_DEBUG_ENABLE
            wxString value = var.value.empty() ? "\"\"" : var.value;
            wxString attributes = wxEmptyString;

            for (const auto& attrib : var.presentationHint.attributes)
            {
                attributes += " " + attrib;
            }

            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__,
                                     __LINE__,
                                     wxString::Format(_("Var: %s = %s , variablesReference: %d  Type: %s, Hint: kind: %s , attributes %s , visibility: %s "),
                                                      var.name,
                                                      value,
                                                      var.variablesReference,
                                                      var.type,
                                                      var.presentationHint.kind,
                                                      attributes,
                                                      var.presentationHint.visibility
                                                     ),
                                     dbg_DAP::LogPaneLogger::LineType::UserDisplay);
          #endif
            watch->SetValue(var.value);
            watch->SetDAPVariableReference(var.variablesReference);
            watch->SetType(var.type);

            if (var.variablesReference > 0)
            {
                watch->SetHasBeenExpanded(false);
                //-watch->SetRangeArray(0, var.variablesReference);
                cbWatch::AddChild(watch, cb::shared_ptr<cbWatch>(new dbg_DAP::DAPWatch(m_pProject, m_pLogger, "updating...", false)));
            }

            break;
        }
    }

    // add watch to watch container
    m_DAP_watches.push_back(watch);
    return watch;
}

// ----------------------------------------------------------------------------
cb::shared_ptr<cbWatch> DBG_DAP_Watches::AddWatch(dbg_DAP::DAPWatch* watch, cb_unused bool update)
// ----------------------------------------------------------------------------
{
    // External call from cbPlugin.h interface or
    // LoadStateFromFile() load of the saved watches file.

    //Sanity check: don't add duplicate watch
    // There, usually, isn't any dups, but it occured once when loading the saved watches.
    for (dbg_DAP::DAPWatchesContainer::iterator it = m_DAP_watches.begin(); it != m_DAP_watches.end(); ++it)
    {
        bool same = (watch->GetSymbol() == (*it)->GetSymbol());
        same &= (watch->GetProject() == (*it)->GetProject());
        wxString watchType; watch->GetType(watchType);
        wxString containerType;  (*it)->GetType(containerType);
        same &= (watchType == containerType);
        //?if (same) return nullptr; // (ph 25/04/16)
        if (same)
        {
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format("Remove watch for \"%s\"", watch->GetSymbol()), dbg_DAP::LogPaneLogger::LineType::Debug);
            cbWatchesDlg* dialog = Manager::Get()->GetDebuggerManager()->GetWatchesDialog();
            dialog->RemoveWatch(cb::shared_ptr<cbWatch> (*it)); // This call removes the watch from the GUI and debugger
            break;
        }
    }

    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format("Add watch for \"%s\"", watch->GetSymbol()), dbg_DAP::LogPaneLogger::LineType::Debug);
    cb::shared_ptr<dbg_DAP::DAPWatch> w(watch);
    m_DAP_watches.push_back(w); // (ph 25/04/02)

////    // Do not call if this call was from the cbPlugin interface // (ph 25/04/03)
////    cbWatchesDlg* dialog = Manager::Get()->GetDebuggerManager()->GetWatchesDialog();
////    dialog->AddWatch(w);   // This call adds the watch to the debugger and GUI
////
////    if (Debugger_State::IsRunning())
////    {
////        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, "Need to wire up watch.", dbg_DAP::LogPaneLogger::LineType::Error);
////    }

    return w;
}

// ----------------------------------------------------------------------------
void DBG_DAP_Watches::DeleteWatch(cb::shared_ptr<cbWatch> watch)
// ----------------------------------------------------------------------------
{
    // Invoked from cbPlugin interface
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, "", dbg_DAP::LogPaneLogger::LineType::Debug);

    cb::shared_ptr<cbWatch> root_watch = cbGetRootWatch(watch);
    dbg_DAP::DAPWatchesContainer::iterator it = std::find(m_DAP_watches.begin(), m_DAP_watches.end(), root_watch);

    if (it == m_DAP_watches.end())
    {
        return;
    }

    if (m_DAP_watches.size() == 1)
    {
        m_DAP_watches.clear();
    }
    else
    {
        m_DAP_watches.erase(it);
    }
}

// ----------------------------------------------------------------------------
bool DBG_DAP_Watches::HasWatch(cb::shared_ptr<cbWatch> watch)
// ----------------------------------------------------------------------------
{
    // Invoked from cbPlugin interface
    if (watch == m_WatchLocalsandArgs)
    {
        return true;
    }

    dbg_DAP::DAPWatchesContainer::iterator it = std::find(m_DAP_watches.begin(), m_DAP_watches.end(), watch);
    return it != m_DAP_watches.end();
}

// ----------------------------------------------------------------------------
void DBG_DAP_Watches::ShowWatchProperties(cb::shared_ptr<cbWatch> watch, DBG_DAP_CallStack* pDAPCallStack)
// ----------------------------------------------------------------------------
{
    // not supported for child nodes or memory ranges!
    if (watch->GetParent() || IsMemoryRangeWatch(watch))
    {
        return;
    }

    cb::shared_ptr<dbg_DAP::DAPWatch> pDAPWatch = cb::static_pointer_cast<dbg_DAP::DAPWatch>(watch);
    dbg_DAP::EditWatchDlg dlg(pDAPWatch, nullptr);
    PlaceWindow(&dlg);

    if (dlg.ShowModal() == wxID_OK)
    {
        DoWatches(pDAPCallStack);
    }
}

// ----------------------------------------------------------------------------
bool DBG_DAP_Watches::SetWatchValue(cb::shared_ptr<cbWatch> watch, [[maybe_unused]] const wxString & value)
// ----------------------------------------------------------------------------
{
    // originarily invoked from watches dlg
    /// Originates from watchesdlg, but is never called anymore
    // Neither GDB/CDB debuggerGDB plugin, nor debuggerGDB_MI plugin ever called this function
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Functionality is never called!"), dbg_DAP::LogPaneLogger::LineType::Error);

    if (!Debugger_State::IsStopped() || !Debugger_State::IsRunning())
    {
        return false;
    }

    cb::shared_ptr<cbWatch> root_watch = cbGetRootWatch(watch);
    dbg_DAP::DAPWatchesContainer::iterator it = std::find(m_DAP_watches.begin(), m_DAP_watches.end(), root_watch);

    if (it == m_DAP_watches.end())
    {
        return false;
    }

    cb::shared_ptr<dbg_DAP::DAPWatch> pDAPWatch = cb::static_pointer_cast<dbg_DAP::DAPWatch>(watch);
    uint64_t variableReference = pDAPWatch->GetDAPVariableReference();
    wxUnusedVar(variableReference);
    //    AddStringCommand("-var-assign " + pDAPWatch->GetID() + " " + value);
    //    m_actions.Add(new dbg_DAP::DAPWatchSetValueAction(*it, static_cast<dbg_DAP::DAPWatch*>(watch), value, m_pLogger));
    //    dbg_DAP::Action * update_action = new dbg_DAP::DAPWatchesUpdateAction(m_watches, m_pLogger);
    //    update_action->SetWaitPrevious(true);
    //    m_actions.Add(update_action);
    return true;
}

// ----------------------------------------------------------------------------
void DBG_DAP_Watches::ExpandWatch(cb::shared_ptr<cbWatch> watch)
// ----------------------------------------------------------------------------
{
    // Invoked from cbPlugin.h interface
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, "", dbg_DAP::LogPaneLogger::LineType::Debug);

    if ( (not Debugger_State::IsStopped()) || (not Debugger_State::IsRunning()) )
    {
        return;
    }

    cb::shared_ptr<cbWatch> root_watch = cbGetRootWatch(watch);
    dbg_DAP::DAPWatchesContainer::iterator it = std::find(m_DAP_watches.begin(), m_DAP_watches.end(), root_watch);

    if (it != m_DAP_watches.end())
    {
        cb::shared_ptr<dbg_DAP::DAPWatch> pDAPWatch = cb::static_pointer_cast<dbg_DAP::DAPWatch>(watch);

        if (not pDAPWatch->HasBeenExpanded())
        {
            //GetDapChildrenVariables will cause an OnVariable() DAP event
            // and OnVariablesCheck() will update the watch tree.
            pDAPWatch->RemoveChildren();
            pDAPWatch->SetDAPChildVariableRequestSequence(
                            m_pDAPClient->GetChildrenVariables(
                                    pDAPWatch->GetDAPVariableReference(),
                                        dap::EvaluateContext::VARIABLES, 0));
        }
    }
}
//// ----------------------------------------------------------------------------
//void DBG_DAP_Watches::ExpandWatch(cb::shared_ptr<cbWatch> watch) // (ph 26/09/26)
//// ----------------------------------------------------------------------------
//{
//    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__,
//        wxEmptyString, dbg_DAP::LogPaneLogger::LineType::Debug);
//
//    if (!Debugger_State::IsStopped() ||
//        !Debugger_State::IsRunning())
//    {
//        return;
//    }
//
//    cb::shared_ptr<cbWatch> rootWatch = cbGetRootWatch(watch);
//
//    const auto rootIt = std::find(m_DAP_watches.begin(), m_DAP_watches.end(), rootWatch);
//
//    if (rootIt == m_DAP_watches.end())
//        return;
//
//    cb::shared_ptr<dbg_DAP::DAPWatch> realWatch =
//        cb::static_pointer_cast<dbg_DAP::DAPWatch>(watch);
//
//    if (!realWatch)
//        return;
//
//    if (realWatch->HasBeenExpanded())
//        return;
//
//    const int variablesReference =
//        realWatch->GetDAPVariableReference();
//
//    if (variablesReference <= 0)
//        return;
//
//    /*
//     * This removes the temporary "Updating..." child. If the adapter
//     * returns no variables, it remains empty; if it returns children,
//     * OnVariablesCheck() inserts those children.
//     */
//    int idx = realWatch->FindChildIndex("...") ; //remove fake "updating..." child
//    if (idx > -1) realWatch->RemoveChild(idx);
//
//    // This issues a request for variables which are returned in OnVariables()
//    const int requestSeq =
//        m_pDAPClient->GetChildrenVariables(
//            variablesReference,
//            dap::EvaluateContext::VARIABLES,
//            0);
//
//    realWatch->SetDAPChildVariableRequestSequence(requestSeq);
//
//#ifdef DAP_DEBUG_ENABLE
//    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__,
//        wxString::Format(_("Expand '%s': variablesReference=%d, request #%d"),
//                    realWatch->GetSymbol(),
//                    variablesReference,
//                    requestSeq),
//        dbg_DAP::LogPaneLogger::LineType::UserDisplay);
//#endif
    // Do not issue tooltip updates now, wait for OnVariables() event
    // to update the watches.
////    The Tooltip update is done at the end of OnVariablesCheck();
////    wxCommandEvent evt(wxEVT_MENU, ShowUpdatedTooltipEventID);
////    evt.SetString(GET_WATCHES_FUNCTION_ID(UpdateDapWatches));
////    OnInitTooltipWatchDone(evt);
//}

// ----------------------------------------------------------------------------
void DBG_DAP_Watches::CollapseWatch(cb::shared_ptr<cbWatch> watch)
// ----------------------------------------------------------------------------
{
    // Invoked from cbPlugin interface

    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Functionality not completed yet!"), dbg_DAP::LogPaneLogger::LineType::Error);

    if (not Debugger_State::IsStopped() || !Debugger_State::IsRunning())
    {
        return;
    }

    cb::shared_ptr<cbWatch> root_watch = cbGetRootWatch(watch);
    dbg_DAP::DAPWatchesContainer::iterator it = std::find(m_DAP_watches.begin(), m_DAP_watches.end(), root_watch);

    if (it != m_DAP_watches.end())
    {
        cb::shared_ptr<dbg_DAP::DAPWatch> pDAPWatch = cb::static_pointer_cast<dbg_DAP::DAPWatch>(watch);

        if (pDAPWatch->HasBeenExpanded() && pDAPWatch->DeleteOnCollapse())
        {
            // m_actions.Add(new dbg_DAP::DAPWatchCollapseAction(*it, pDAPWatch, m_watches, m_pLogger));
            asm("nop"); /**Debugging**/
        }
    }
}
// ----------------------------------------------------------------------------
bool DBG_DAP_Watches::UpdateSymbolWatch(cb_unused cb::shared_ptr<cbWatch> watch, DBG_DAP_CallStack* pDAPCallStack, wxRect rect)
// ----------------------------------------------------------------------------
{
    // Invoked from the cbPlugin interface or watchesdlg::OnMenuUpdate()

    if (not Debugger_State::IsRunning())
        return false;


    //-Done- m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Functionality supported"), dbg_DAP::LogPaneLogger::LineType::Error);
    dbg_DAP::DAPWatchesContainer::iterator it = std::find(m_DAP_watches.begin(), m_DAP_watches.end(), watch);

    if (it == m_DAP_watches.end())
    {
        return false;
    }

    cb::shared_ptr<dbg_DAP::DAPWatch> pDAPWatch = cb::static_pointer_cast<dbg_DAP::DAPWatch>(watch);
    m_pValueSymbolWatch = pDAPWatch;
    //-pDAPWatch->SetRect(rect);

    if (pDAPWatch)
    {
        // Evaluate the watch to get its DAP variableReference
        EvaluateSymbolWatchWithCallback(pDAPWatch, pDAPCallStack, rect); // (ph 25/04/06)
        PushCallback(GET_WATCHES_FUNCTION_ID(OnUpdateSymbolEvaluateDone));
        if (not pDAPWatch->GetDAPVariableReference())
        {
            // Have to wait for the DAP event to occur
            return false;
        }

        // Get the DAP child variables for this symbol
        // Use the above MakeCallback for OnUpdateSymbolEvaluateDone
        DispatchNextCallback();
    }

    return true; // causes a callback from OnVariablesCheck()
}
// ----------------------------------------------------------------------------
void DBG_DAP_Watches::EvaluateSymbolWatchWithCallback(cb::shared_ptr<dbg_DAP::DAPWatch> pDAPWatch,
                                        DBG_DAP_CallStack* pDAPCallStack, wxRect rect) // (ph 25/04/06)
// ----------------------------------------------------------------------------
{
    // Evaluate watch text

    int activeStackFrame = pDAPCallStack->GetActiveStackFrame();
    if (activeStackFrame < 0) return; //(ph 2025/01/26)

    cbStackFrame::ConstPointer pStackFrame = pDAPCallStack->GetStackFrame(activeStackFrame);
    const dbg_DAP::cbStackFrameXtn* pXtn = static_cast<const dbg_DAP::cbStackFrameXtn*>(pStackFrame.get());
    int stackID = 0;
    if (pXtn)
        stackID = pXtn->GetDAPStackId();
    wxString token = pDAPWatch->GetSymbol();

    m_pDAPClient->EvaluateExpression(
        token, stackID, dap::EvaluateContext::WATCH,
        [this, token, pDAPWatch, rect](bool success, const wxString& result, const wxString& type, int variablesReference) {
            EvaluateSymbolWatchCallback(success, result, type, variablesReference, token, pDAPWatch, rect);
        }
    );
}
// ----------------------------------------------------------------------------
void DBG_DAP_Watches::EvaluateSymbolWatchCallback(bool success, const wxString& result,
                        const wxString& type, int variablesReference,
                        const wxString& text, cb::shared_ptr<dbg_DAP::DAPWatch> pDAPWatch,
                        [[maybe_unused]] wxRect rect)
// ----------------------------------------------------------------------------
{
    // Shows result of EvaluateExpression(symbol) for watch
    // This function was called back afer DAP responds to the evaluate

    wxString output;
    if (!success)
    {
        output << "ERROR: failed to evaluate expression: `" << text << "`";
        // AddLog(output);
        Manager::Get()->GetLogManager()->DebugLogError(output);
        return;
    }
    output << text << " = " << result << " [" << type << "]. variablesReference: " << variablesReference;
    // AddLog(output);
    Manager::Get()->GetLogManager()->DebugLog(output);

    //-cb::shared_ptr<dbg_DAP::DAPWatch> pWatch(new dbg_DAP::DAPWatch(m_pProject, m_pLogger, text, true,true));
    pDAPWatch->SetValue(result);
    pDAPWatch->SetType(type);
    pDAPWatch->SetForTooltip(false);
    pDAPWatch->SetDAPVariableReference(variablesReference);

    DispatchNextCallback();
}
// ----------------------------------------------------------------------------
bool DBG_DAP_Watches::InitializeTooltipWatch(cb_unused cb::shared_ptr<cbWatch> watch, DBG_DAP_CallStack* pDAPCallStack, wxRect rect)
// ----------------------------------------------------------------------------
{
    // Invoked from the cbPlugin interface or watchesdlg::OnMenuUpdate()

    if (not Debugger_State::IsRunning())
        return false;


    //-Done- m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Functionality supported"), dbg_DAP::LogPaneLogger::LineType::Error);
    dbg_DAP::DAPWatchesContainer::iterator it = std::find(m_DAP_watches.begin(), m_DAP_watches.end(), watch);

    if (it == m_DAP_watches.end())
    {
        return false;
    }

    cb::shared_ptr<dbg_DAP::DAPWatch> pDAPWatch = cb::static_pointer_cast<dbg_DAP::DAPWatch>(watch);
    m_pValueToolTipWatch = pDAPWatch;
    pDAPWatch->SetRect(rect);

    if (pDAPWatch)
    {
        // Evaluate the watch to get its DAP variableReference
        EvaluateTooltipWatchWithCallback(pDAPWatch, pDAPCallStack, rect); // (ph 25/04/06)
        // control will return to EvaluateTooltipWatchCallback()
        // after DAP executes the Expression() statement in
        // EvalueateToolTipWatchWithCallback();
    }

    // The return here is made before EvaluateTooltipWatchCallback()
    // obtains control.
    return true;
}
// ----------------------------------------------------------------------------
void DBG_DAP_Watches::EvaluateTooltipWatchWithCallback(cb::shared_ptr<dbg_DAP::DAPWatch> pDAPWatch,
                                        DBG_DAP_CallStack* pDAPCallStack, wxRect rect) // (ph 25/04/06)
// ----------------------------------------------------------------------------
{
    // Issue an Evaluate() to get the watch variableReference

    int activeStackFrame = pDAPCallStack->GetActiveStackFrame();
    if (activeStackFrame < 0) return; //(ph 2025/01/26)

    cbStackFrame::ConstPointer pStackFrame = pDAPCallStack->GetStackFrame(activeStackFrame);
    const dbg_DAP::cbStackFrameXtn* pXtn = static_cast<const dbg_DAP::cbStackFrameXtn*>(pStackFrame.get());
    int stackID = 0;
    if (pXtn)
        stackID = pXtn->GetDAPStackId();
    wxString token = pDAPWatch->GetSymbol();
    //2:
    m_pDAPClient->EvaluateExpression(
        token, stackID, dap::EvaluateContext::WATCH,
        [this, token, pDAPWatch, rect](bool success, const wxString& result, const wxString& type, int variablesReference) {
            EvaluateTooltipWatchCallback(success, result, type, variablesReference, token, pDAPWatch, rect);
        }
    );
}
// ----------------------------------------------------------------------------
void DBG_DAP_Watches::EvaluateTooltipWatchCallback(bool success, const wxString& result,
                        const wxString& type, int variablesReference,
                        const wxString& text, cb::shared_ptr<dbg_DAP::DAPWatch> pDAPWatch,
                        [[maybe_unused]] wxRect rect)
// ----------------------------------------------------------------------------
{
    // Shows result of EvaluateWatchWithCallback() for watch text/token
    // The Evaluate() expression response is now available
    // We're only trying to find out if there will be any children,
    // not yet insert them to the watch tree. Expand() will do that.

    wxString output;
    if (not success)
    {
        output << "ERROR: failed to evaluate expression: `" << text << "`";
        // AddLog(output);
        Manager::Get()->GetLogManager()->DebugLogError(output);
        return;
    }

    output << text << " = " << result << " [" << type << "]. variablesReference: " << variablesReference;
    // AddLog(output);
    Manager::Get()->GetLogManager()->DebugLog(output);

    //-cb::shared_ptr<dbg_DAP::DAPWatch> pWatch(new dbg_DAP::DAPWatch(m_pProject, m_pLogger, text, true,true));
    pDAPWatch->SetValue(result);
    pDAPWatch->SetType(type);
    pDAPWatch->SetForTooltip(true);
    pDAPWatch->SetDAPVariableReference(variablesReference);

    // Get the DAP child variables for this symbol
    if (not m_pValueToolTipWatch)
        return;

    //-if (m_pValueToolTipWatch->GetDAPVariableReference())
    // update vars with no children (no variableReference) also // (ph 26/10/08)
    {

        // Set a callback for after the child variables have been parsed
        // by OnVariables() DAP event.
        // ----------------------------------------------------------
        PushCallback(GET_WATCHES_FUNCTION_ID(OnInitTooltipWatchDone));
        // ----------------------------------------------------------
        // This will replace the parent variables with child variables
        // and invoke OnInitTooltipWatchDone()
        int request_seq =
            GetChildrenVariablesReqSeq(m_pValueToolTipWatch->GetDAPVariableReference());
        if (request_seq)
            m_pValueToolTipWatch->SetDAPChildVariableRequestSequence(request_seq);
    }
    return; // causes a callback from OnVariablesCheck()

}
// ----------------------------------------------------------------------------
void DBG_DAP_Watches::OnInitTooltipWatchDone(wxCommandEvent& dapEvent) // (ph 26/10/02)
// ----------------------------------------------------------------------------
{
    // Received event after OnVariables() parsed the children variables
    // But here we're only interested that children exit.
    // We don't tack the children onto the parent yet, Expand() does that.
    // Fill in the tooltip watch parent and query for children

    if ( (not (__func__ == dapEvent.GetString())) or (not m_pValueToolTipWatch))
    {
        dapEvent.Skip();
        return;
    }
    //-Done- m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Functionality supported"), dbg_DAP::LogPaneLogger::LineType::Error);
    dbg_DAP::DAPWatchesContainer::iterator it = std::find(m_DAP_watches.begin(), m_DAP_watches.end(), m_pValueToolTipWatch);

    if (it == m_DAP_watches.end())
        return;

    if (Debugger_State::IsRunning())
    {
        //  For DAP, use VariablesRequest //(ph 2024/11/01)
        cb::shared_ptr<dbg_DAP::DAPWatch> pDAPWatch = cb::static_pointer_cast<dbg_DAP::DAPWatch>(m_pValueToolTipWatch);

        if (not m_stackdapvariables.size())
        {
            // There will be no children, the variables stack is empty
            pDAPWatch->RemoveChildren();
            pDAPWatch->SetHasBeenExpanded(false);
        }
        else // add a place holder for future expansion of child vars
        {
            pDAPWatch->RemoveChildren();
            pDAPWatch->SetHasBeenExpanded(false);
            AppendNullChild(pDAPWatch);
        }

        if (pDAPWatch and pDAPWatch->GetForTooltip())
        {
            bool shown = Manager::Get()->GetDebuggerManager()->GetInterfaceFactory()->ShowValueTooltip(pDAPWatch, pDAPWatch->GetRect());
            if (not shown)
            {
               Manager::Get()->GetDebuggerManager()->GetActiveDebugger()->DeleteWatch(pDAPWatch);
               m_pValueToolTipWatch = nullptr;
            }

            return;
        }

    }
}
// ----------------------------------------------------------------------------
void DBG_DAP_Watches::OnUpdateSymbolEvaluateDone(wxCommandEvent& dapEvent)
// ----------------------------------------------------------------------------
{
    if ( not (__func__ == dapEvent.GetString()) )
    {
        dapEvent.Skip();
        return;
    }

    // Get the DAP child variables for this symbol
    if (not m_pValueSymbolWatch)
        return;


    //-if (m_pValueSymbolWatch->GetDAPVariableReference())
    // Allow update for non-child vars also // (ph 26/10/08)
    {
        // ------------------------------------------------------------------
        PushCallback(GET_WATCHES_FUNCTION_ID(OnUpdateSymbolWatchDone));
        // ------------------------------------------------------------------
        // This will clobber the parent variables with any child variables
        // and invoke OnInitTooltipWatchDone()
        int request_seq =
            GetChildrenVariablesReqSeq(m_pValueSymbolWatch->GetDAPVariableReference());
        if (request_seq)
            m_pValueSymbolWatch->SetDAPChildVariableRequestSequence(request_seq);
    }
    return; // causes a callback from OnVariablesCheck()

}
// ----------------------------------------------------------------------------
void DBG_DAP_Watches::OnUpdateSymbolWatchDone(wxCommandEvent& dapEvent) // (ph 26/10/02)
// ----------------------------------------------------------------------------
{
    // Received event for children variables
    // Fill in the tooltip watch parent and query for children

    if ( (not (__func__ == dapEvent.GetString())) or (not m_pValueSymbolWatch))
    {
        //wxString whoisit = dapEvent.GetString(); // **Debugging**
        dapEvent.Skip();
        return;
    }
    //-Done- m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Functionality supported"), dbg_DAP::LogPaneLogger::LineType::Error);
    dbg_DAP::DAPWatchesContainer::iterator it = std::find(m_DAP_watches.begin(), m_DAP_watches.end(), m_pValueSymbolWatch);

    if (it == m_DAP_watches.end())
        return;

    if (Debugger_State::IsRunning())
    {
        //  For DAP, use VariablesRequest //(ph 2024/11/01)
        cb::shared_ptr<dbg_DAP::DAPWatch> pDAPWatch = cb::static_pointer_cast<dbg_DAP::DAPWatch>(m_pValueSymbolWatch);
        if (not m_stackdapvariables.size())
        {
            // There will be no children
            pDAPWatch->RemoveChildren();
            pDAPWatch->SetHasBeenExpanded(false);
        }
        else
        {
            pDAPWatch->RemoveChildren();
            AppendNullChild(pDAPWatch);
            pDAPWatch->SetHasBeenExpanded(false);
        }

        if (pDAPWatch and pDAPWatch->GetForTooltip())
        {
            bool shown = Manager::Get()->GetDebuggerManager()->GetInterfaceFactory()->ShowValueTooltip(pDAPWatch, pDAPWatch->GetRect());
            if (not shown)
            {
                Manager::Get()->GetDebuggerManager()->GetActiveDebugger()->DeleteWatch(pDAPWatch);
            }

            m_pValueSymbolWatch = nullptr;

            return;
        }

    }
}

// ----------------------------------------------------------------------------
void DBG_DAP_Watches::DoWatches(DBG_DAP_CallStack* pDAPCallStack)
// ----------------------------------------------------------------------------
{
    if (not Debugger_State::IsRunning())
        return;

    RefreshUserWatches(pDAPCallStack); // (ph 26/12/23)

    dbg_DAP::DebuggerConfiguration& config = GetActiveConfigEx();
    //-unused- cbProject* pProject = Manager::Get()->GetProjectManager()->GetActiveProject();
    bool bWatchFuncLocalsArgs = config.GetFlag(dbg_DAP::DebuggerConfiguration::WatchFuncLocalsArgs);

    if (not bWatchFuncLocalsArgs) return;  //watches not enabled
    // watches window must be visible, else ignore the request
    if (not IsWindowReallyShown(Manager::Get()->GetDebuggerManager()->GetWatchesDialog()->GetWindow()))
       return;

    if (not m_WatchLocalsandArgs)
    {
        // This is an initialization call
        m_WatchLocalsandArgs = cb::shared_ptr<dbg_DAP::DAPWatch>(new dbg_DAP::DAPWatch(m_pProject, m_pLogger, "Function locals and arguments", false));
        m_WatchLocalsandArgs->Expand(true);
        m_WatchLocalsandArgs->MarkAsChanged(false);
        cbWatchesDlg * watchesDialog = Manager::Get()->GetDebuggerManager()->GetWatchesDialog();
        watchesDialog->AddSpecialWatch(m_WatchLocalsandArgs, true);
        // (ph 26/12/20)
        m_WatchLocalsandArgs->SetType(":container:");
        m_DAP_watches.push_back(m_WatchLocalsandArgs);// now is child of m_DAP_watches

        return; // This was an initialization call
    }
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
cb::shared_ptr<cbWatch> DBG_DAP_Watches::AddMemoryRange(uint64_t llAddress, uint64_t llSize, const wxString & symbol, [[maybe_unused]] bool update)
// ----------------------------------------------------------------------------
{
    /// No calls or interface exists for AddMemoryRange in either cdb/gdb or debuggerMI //(ph 2024/11/02)
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Functionality not supported yet!"), dbg_DAP::LogPaneLogger::LineType::Error);
    cb::shared_ptr<dbg_DAP::DAPMemoryRangeWatch> watch(new dbg_DAP::DAPMemoryRangeWatch(m_pProject, m_pLogger, llAddress, llSize, symbol));
    //
    //    watch->SetSymbol(symbol);
    //    watch->SetAddress(llAddress);
    //
    //    m_memoryRanges.push_back(watch);
    //    m_mapWatchesToType[watch] = dbg_DAP::DAPWatchType::MemoryRange;
    //
    //    if (IsRunning())
    //    {
    //        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format("Adding watch for: address: %#018llx  size:%lld", llAddress, llSize), dbg_DAP::LogPaneLogger::LineType::Warning);
    //        m_actions.Add(new dbg_DAP::DAPMemoryRangeWatchCreateAction(watch, m_pLogger));
    //    }
    //
    return watch;
}


// ----------------------------------------------------------------------------
bool DBG_DAP_Watches::IsMemoryRangeWatch(const cb::shared_ptr<cbWatch> & watch)
// ----------------------------------------------------------------------------
{
    dbg_DAP::DAPMapWatchesToType::const_iterator it = m_mapWatchesToType.find(watch);

    if (it == m_mapWatchesToType.end())
    {
        return false;
    }
    else
    {
        return (it->second == dbg_DAP::DAPWatchType::MemoryRange);
    }
}

// "================================================================================================"
// "     __  __   ___   ____     ____                                                               "
// "    |  \/  | |_ _| / ___|   / ___|                                                              "
// "    | |\/| |  | |  \___ \  | |                                                                  "
// "    | |  | |  | |   ___) | | |___                                                               "
// "    |_|  |_| |___| |____/   \____|                                                              "
// "                                                                                                "
// "================================================================================================"

void DBG_DAP_Watches::DAPDebuggerResetData([[maybe_unused]] dbg_DAP::ResetDataType bClearAllData)
{
    m_LocalsRequestSeq = 0;
    m_RegisterRequestSeqs.clear();
    m_RequestedGPRegs  = false;
    m_RequestedFloats  = false;
}

// "================================================================================================"
// "         ____       _     __     __  _____     ____    _____      _      _____   _____          "
// "        / ___|     / \    \ \   / / | ____|   / ___|  |_   _|    / \    |_   _| | ____|         "
// "        \___ \    / _ \    \ \ / /  |  _|     \___ \    | |     / _ \     | |   |  _|           "
// "         ___) |  / ___ \    \ V /   | |___     ___) |   | |    / ___ \    | |   | |___          "
// "        |____/  /_/   \_\    \_/    |_____|   |____/    |_|   /_/   \_\   |_|   |_____|         "
// "                                                                                                "
// "================================================================================================"

// ----------------------------------------------------------------------------
bool DBG_DAP_Watches::SaveStateToFile(cbProject * pProject)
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

    // ********************  Save Watches ********************
    tinyxml2::XMLElement * pElementWatchesList = doc.NewElement("WatchesList");
    pElementWatchesList->SetAttribute("count", static_cast<int64_t>(m_DAP_watches.size()));
    tinyxml2::XMLNode * pWatchesMasterNode = rootnode->InsertEndChild(pElementWatchesList);

    for (dbg_DAP::DAPWatchesContainer::iterator it = m_DAP_watches.begin(); it != m_DAP_watches.end(); ++it)
    {
        dbg_DAP::DAPWatch & watch = **it;

        if (watch.GetProject() == pProject)
        {
            if (watch.ForTooltip()) continue; // don't save tooltip watches //(ph 2024/05/28)
            watch.SaveWatchToXML(pWatchesMasterNode);
        }
    }

    // ********************  Save Memory Range Watches ********************
    //    tinyxml2::XMLElement* pElementMemoryRangeList = doc.NewElement("MemoryRangeList");
    //    pElementMemoryRangeList->SetAttribute("count", m_memoryRanges.size());
    //    tinyxml2::XMLNode* pMemoryRangeMasterNode = rootnode->InsertEndChild(pElementMemoryRangeList);
    //
    //    for (dbg_DAP::DAPMemoryRangeWatchesContainer::iterator it = m_memoryRanges.begin(); it != m_memoryRanges.end(); ++it)
    //    {
    //        dbg_DAP::DAPMemoryRangeWatch& memoryRange = **it;
    //
    //        if (memoryRange.GetProject() == pProject)
    //        {
    //            memoryRange.SaveWatchToXML(pMemoryRangeMasterNode);
    //        }
    //    }
    // ********************  Save XML to disk ********************
    return doc.SaveFile(cbU2C(fname.GetFullPath()), false);
}

// ----------------------------------------------------------------------------
bool DBG_DAP_Watches::LoadStateFromFile(cbProject * pProject)
// ----------------------------------------------------------------------------
{
    ///#warning LoadStateFromFile() disabled
    /// FIXME (ph#): concatenating watches rather than replaceing them? // (ph 26/12/23)
    // This function is pushing massive fake watches onto m_DAP_watches
    return false;


    if (not pProject) return false;

    wxString projectFilename = pProject->GetFilename();

    if (projectFilename.IsEmpty())
        return false;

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

    // ******************** Load watches ********************
    tinyxml2::XMLElement * pElementWatchesList = root->FirstChildElement("WatchesList");

    if (pElementWatchesList)
    {
        for (tinyxml2::XMLElement * pWatchElement = pElementWatchesList->FirstChildElement("Watch");
                pWatchElement;
                pWatchElement = pWatchElement->NextSiblingElement())
        {
            wxString DAPWatchClassName = dbg_DAP::ReadChildNodewxString(pWatchElement, "DAPWatchClassName");

            if (DAPWatchClassName.IsSameAs("DAPWatch"))
            {
                dbg_DAP::DAPWatch * watch = new dbg_DAP::DAPWatch(pProject, m_pLogger, "", false);
                watch->LoadWatchFromXML(pWatchElement);

                if (not watch->GetSymbol().IsEmpty())
                {
                    // See debuggermenu.cpp DebuggerMenuHandler::OnAddWatch(...) function
                    // This call adds the watch to the debugger and GUI watch dialog also
                    cb::shared_ptr<cbWatch> watchAdded = AddWatch(watch, true);
                }
            }
        }
    }

    // ******************** Load Memory Range Watches ********************
    //    tinyxml2::XMLElement* pElementMemoryRangeList = root->FirstChildElement("MemoryRangeList");
    //    if (pElementMemoryRangeList)
    //    {
    //        for(    tinyxml2::XMLElement* pWatchElement = pElementMemoryRangeList->FirstChildElement("MemoryRangeWatch");
    //                pWatchElement;
    //                pWatchElement = pWatchElement->NextSiblingElement())
    //        {
    //            wxString DAPMemoryRangeWatchName = dbg_DAP::ReadChildNodewxString(pWatchElement, "DAPMemoryRangeWatch");
    //            if (DAPMemoryRangeWatchName.IsSameAs("DAPMemoryRangeWatch"))
    //            {
    //                dbg_DAP::DAPMemoryRangeWatch* memoryRangeWatch = new dbg_DAP::DAPMemoryRangeWatch(pProject, m_pLogger, 0, 0, wxEmptyString );
    //                memoryRangeWatch->LoadWatchFromXML(pWatchElement, this);
    //            }
    //        }
    //    }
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

/// DAP server responded to our `initialize` request
// ----------------------------------------------------------------------------
void DBG_DAP_Watches::OnInitializedEvent(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    // got initialized event, place breakpoints and continue
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    dap::InitializeResponse * response_data = event.GetDapResponse()->As<dap::InitializeResponse>();

    if (response_data)
    {
        if (response_data->success)
        {
            // Setup initial data watches
            CreateStartWatches();
        }
    }
}

/// Received a response to `GetFrames()` call
// ----------------------------------------------------------------------------
void DBG_DAP_Watches::OnScopes(DAPEvent & event)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Received event"), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    dap::ScopesResponse * resp = event.GetDapResponse()->As<dap::ScopesResponse>();

    m_RequestedGPRegs = m_RequestedFloats = false; //(ph 2024/08/10)

    if (resp)
    {
        m_stackdapvariables.clear();

        for (const dap::Scope & scope : resp->scopes)
        {
            if (
                (scope.name.IsSameAs("Locals", false) /* &&  scope.presentationHint.IsSameAs("Locals", false) */)
                ||
                (scope.name.IsSameAs("Globals", false))
                ||
                (scope.name.IsSameAs("Registers", false) /*&&  scope.presentationHint.IsSameAs("Registers", false)*/)
            )
            {
                //-m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, wxString::Format(_("Do not request variables for %s."), scope.name), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
                if (scope.name.IsSameAs("Registers", /*matchCase*/false))
                {
                    // If the window is not shown, no need to ask for "CPU Registers"
                    // FYI: Do not use IsWindowIsReallyShown(). It reports false on first showing.
                    wxWindow* pWindow = Manager::Get()->GetDebuggerManager()->GetCPURegistersDialog()->GetWindow();
                    if (pWindow and pWindow->IsShownOnScreen())
                    {
                        // Log the fact that we're requesting the register values
                        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Requesting Register values."), dbg_DAP::LogPaneLogger::LineType::UserDisplay);

                        // Use the variablesReference from the "Registers" scope to request the actual register values
                        m_RegistersRequestSeq = m_pDAPClient->GetChildrenVariables(scope.variablesReference, dap::EvaluateContext::VARIABLES, 0);
                    }
                }
                if (scope.name.IsSameAs("Locals", /*matchCase*/false)) // (ph 26/12/20)
                {
                    // If the window is not shown, no need to ask for "CPU Registers"
                    // FYI: Do not use IsWindowIsReallyShown(). It reports false on first showing.
                    wxWindow* pWindow = Manager::Get()->GetDebuggerManager()->GetWatchesDialog()->GetWindow();
                    if (pWindow and pWindow->IsShownOnScreen())
                    {
                        // Log the fact that we're requesting the register values
                        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Requesting Locals values."), dbg_DAP::LogPaneLogger::LineType::UserDisplay);

                        // Use the variablesReference from the "Registers" scope to request the actual register values
                        m_LocalsRequestSeq = m_pDAPClient->GetChildrenVariables(scope.variablesReference, dap::EvaluateContext::VARIABLES, 0);
                    }
                }
            }
            else
            {
                m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, _("Requesting Variable values."), dbg_DAP::LogPaneLogger::LineType::UserDisplay);
                m_pDAPClient->GetChildrenVariables(scope.variablesReference, dap::EvaluateContext::VARIABLES, 0);
            }
        }
    }
}
// ------------------------------------------------------------------
cb::shared_ptr<dbg_DAP::DAPWatch> DBG_DAP_Watches::MakeWatchFromVariable(
                        const wxString& displayName, const dap::Variable& var) // (ph 26/12/21)
// ------------------------------------------------------------------
{
    cb::shared_ptr<dbg_DAP::DAPWatch> w(
        new dbg_DAP::DAPWatch(m_pProject, m_pLogger, displayName, false));

    w->SetValue(var.value.empty() ? wxString("\"\"") : wxString(var.value));
    w->SetDAPVariableReference(var.variablesReference);
    w->SetType(var.type);
    w->MarkAsChanged(false);    // (ph 26/12/21)

    if (var.variablesReference > 0)
    {
        w->SetHasBeenExpanded(false);
        AppendNullChild(w);          // this placeholder makes the '>' appear
    }
    else
        w->SetHasBeenExpanded(true);

    return w;
}
// ----------------------------------------------------------------------------
bool DBG_DAP_Watches::AddWatchChildByRequestSequence(
                        cb::shared_ptr<dbg_DAP::DAPWatch> pWatch,
                        int requestSeq,
                        const dap::Variable& var)
// ----------------------------------------------------------------------------
{
    if ((not pWatch) ||
            pWatch->GetDAPChildVariableRequestSequence() != requestSeq)
    {
        return false;
    }

    // Keep the received protocol name (var.name) unchanged.
    // This fallback provides a UI label for an empty var.name, not an evaluatable expression.
    wxString displayName = var.name;

    if (displayName.empty())
    {
        const wxString type = var.type;

        if (type.Find("anonymous union") != wxNOT_FOUND)
            displayName = "<anonymous union>";
        else if (type.Find("anonymous struct") != wxNOT_FOUND)
            displayName = "<anonymous struct>";
        else
            displayName = "<anonymous>";

        #ifdef DAP_DEBUG_ENABLE
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__,
            wxString::Format(
                        _("Unnamed watch child; set to display as %s "
                          "(variablesReference %d, type %s)"),
                        displayName,
                        var.variablesReference,
                        type),
                    dbg_DAP::LogPaneLogger::LineType::Debug);
        #endif
    }

    #ifdef DAP_DEBUG_ENABLE
    wxString attributes;

    for (const auto& attrib : var.presentationHint.attributes)
        attributes += " " + attrib;

    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__,
        wxString::Format(
            _("Child found for request #%d   Var: %s  (%d) = %s , "
              "Type: %s, Hint: kind: %s , attributes %s , visibility: %s "),
            requestSeq,
            displayName,
            var.variablesReference,
            var.value,
            var.type,
            var.presentationHint.kind,
            attributes,
            var.presentationHint.visibility),
        dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    #endif

    cb::shared_ptr<dbg_DAP::DAPWatch> childWatch(
        new dbg_DAP::DAPWatch(m_pProject, m_pLogger, displayName, false));

    childWatch->SetValue(var.value);
    childWatch->SetDAPVariableReference(var.variablesReference);
    childWatch->SetType(var.type);

    if (var.variablesReference > 0)
    {
        childWatch->SetHasBeenExpanded(false);
        AppendNullChild(childWatch);
    }
    else
    {
        // A leaf has no pending child expansion.
        childWatch->SetHasBeenExpanded(true);
    }

    cbWatch::AddChild(pWatch, childWatch);
    return true;
}
// ----------------------------------------------------------------------------
void DBG_DAP_Watches::OnVariables(DAPEvent& event)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__,
        _("Received event"),
        dbg_DAP::LogPaneLogger::LineType::UserDisplay);

    dap::VariablesResponse* resp =
        event.GetDapResponse()->As<dap::VariablesResponse>();

    if (!resp)
        return;

    // Classify the whole response once, before the per-variable loop
    const bool isLocalsResponse =
        (m_LocalsRequestSeq != 0) && (resp->request_seq == m_LocalsRequestSeq);

    // FIX: registers are identified by the request that asked for them,
    // not by the sticky m_Requested* flags.
    const bool isRegisterResponse =
        m_RegisterRequestSeqs.count(resp->request_seq) > 0;

    std::vector<dap::Variable>       localVariables;     // FIX: keeps order and variablesReference
    std::map<wxString, wxString>     cpuRegisterData;
    std::map<wxString, wxString>     cpuRegisterInterpreted;

    m_stackdapvariables.clear();

    for (const dap::Variable& var : resp->variables)
    {
        const wxString value =
            var.value.empty() ? "\"\"" : var.value;

        // FIX: classify from this variable and this response only
        const bool isRegister =
            isRegisterResponse ||
            var.name.EndsWith("Registers") ||
            var.presentationHint.kind == "register";

        if (isRegister)
        {
            const wxString button =
                var.variablesReference > 0 ? "> " : "  ";

            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__,
                wxString::Format(
                    _("Var: %s  (%d) %s = %s , Type: %s, "
                      "Hint: kind: %s , attributes %s , visibility: %s "),
                    button,
                    var.variablesReference,
                    var.name,
                    value,
                    var.type,
                    var.presentationHint.kind,
                    wxEmptyString,
                    var.presentationHint.visibility),
                dbg_DAP::LogPaneLogger::LineType::UserDisplay);

            // Category nodes: ask for their children once per stopped state.
            // The flags now only guard against duplicate requests.
            if (var.name == "General Purpose Registers" && not m_RequestedGPRegs)
            {
                m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__,
                    wxString::Format(
                        _("Requesting values for %s with variablesReference %d."),
                        var.name, var.variablesReference),
                    dbg_DAP::LogPaneLogger::LineType::UserDisplay);

                const int seq = m_pDAPClient->GetChildrenVariables(
                    var.variablesReference,
                    dap::EvaluateContext::VARIABLES,
                    0);

                m_RegisterRequestSeqs.insert(seq);
                m_RequestedGPRegs = true;
            }
            else if (var.name == "Floating Point Registers" && not m_RequestedFloats)
            {
                m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__,
                    wxString::Format(
                        _("Requesting values for %s with variablesReference %d."),
                        var.name, var.variablesReference),
                    dbg_DAP::LogPaneLogger::LineType::UserDisplay);

                const int seq = m_pDAPClient->GetChildrenVariables(
                    var.variablesReference,
                    dap::EvaluateContext::VARIABLES,
                    0);

                m_RegisterRequestSeqs.insert(seq);
                m_RequestedFloats = true;
            }

            // Category nodes may have an empty value; only real values are shown.
            // Note: 'value' is never empty here (empty becomes "\"\""), so test var.value.
            if (not var.value.empty())                  // FIX: test the original value
            {
                wxString restOfString;
                wxString valueString = dbg_DAP::ExtractRegisterHexData(value, restOfString);
                cpuRegisterData[var.name]        = valueString;
                cpuRegisterInterpreted[var.name] = restOfString;
            }
        }
        else if (isLocalsResponse)
        {
            localVariables.push_back(var);  // keep the whole variable for change c0mparison
        }
        // Otherwise this is a Globals response or a watch expansion;
        // OnVariablesCheck() handles it.

        #ifdef DAP_DEBUG_ENABLE
        {
            const wxString button =
                var.variablesReference > 0 ? "> " : "  ";

            wxString attributes;
            for (const auto& attrib : var.presentationHint.attributes)
                attributes += " " + attrib;

            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__,
                wxString::Format(
                    _("Var: %s  (%d) %s = %s , Type: %s, "
                      "Hint: kind: %s , attributes %s , visibility: %s "),
                    button,
                    var.variablesReference,
                    var.name,
                    value,
                    var.type,
                    var.presentationHint.kind,
                    attributes,
                    var.presentationHint.visibility),
                dbg_DAP::LogPaneLogger::LineType::UserDisplay);
        }
        #endif
    }

    // Logging only
    for (const dap::Variable& v : localVariables)
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__,
            wxString::Format(_("LocalVar: %s = %s"), v.name, v.value),
            dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    }

    for (const auto& regVar : cpuRegisterData)
    {
        m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__,
            wxString::Format(_("RegVar: %s = %s"), regVar.first, regVar.second),
            dbg_DAP::LogPaneLogger::LineType::UserDisplay);
    }

    // Must run for every response, including an empty variables array.
    // Resolves the requesting watch and clears "Updating..." / false '>' arrows.
    OnVariablesCheck(event);

    // Registers are updated only if this response contained register values
    if (not cpuRegisterData.empty())
        m_pInforRegisters->OnCPURegistersResponse(cpuRegisterData, cpuRegisterInterpreted);

    // Locals: update even when empty so a frame with no locals clears the old list
    if (isLocalsResponse and m_WatchLocalsandArgs)
    {
        m_WatchLocalsandArgs->RemoveChildren();

        std::map<wxString, wxString> currentLocals;

        for (const dap::Variable& v : localVariables)
        {
            cb::shared_ptr<dbg_DAP::DAPWatch> w = MakeWatchFromVariable(v.name, v);

            wxString newValue;
            w->GetValue(newValue);

            auto prev = m_PreviousLocals.find(v.name);
            const bool changed = (prev != m_PreviousLocals.end()) && (prev->second != newValue);
            w->MarkAsChanged(changed);

            currentLocals[v.name] = newValue;
            cbWatch::AddChild(m_WatchLocalsandArgs, w);
        }

        // preserve the current values as "previous stop" values
        m_PreviousLocals.swap(currentLocals);
    }

    UpdateDAPWatches(int(cbDebuggerPlugin::DebugWindows::Watches));
    DispatchNextCallback();
}
// ----------------------------------------------------------------------------
void DBG_DAP_Watches::OnVariablesCheck(DAPEvent& event)
// ----------------------------------------------------------------------------
{
    m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__,
            _("Received event"),
            dbg_DAP::LogPaneLogger::LineType::UserDisplay);

    dap::VariablesResponse* resp =
        event.GetDapResponse()->As<dap::VariablesResponse>();

    if (resp)
    {
        m_stackdapvariables.clear();

        const int requestSeq = resp->request_seq;

        cb::shared_ptr<dbg_DAP::DAPWatch> pDAPWatch =
            FindWatchByRequestSequence(requestSeq);

        // Resolve the parent before removing its old children.
        // This also handles a response containing zero variables.
        if (pDAPWatch)
        {
            pDAPWatch->RemoveChildren();
            pDAPWatch->SetHasBeenExpanded(true);
        }

        for (const dap::Variable& var : resp->variables)
        {
            // Preserve the original response, including an empty name.
            m_stackdapvariables.push_back(var);

        #ifdef DAP_DEBUG_ENABLE
            const wxString button =
                var.variablesReference > 0 ? "> " : "  ";

            const wxString value =
                var.value.empty() ? "\"\"" : var.value;

            wxString attributes;

            for (const auto& attrib : var.presentationHint.attributes)
                attributes += " " + attrib;

            m_pLogger->LogDAPMsgType(
                __PRETTY_FUNCTION__,
                __LINE__,
                wxString::Format(
                    _("Var: %s  (%d) %s = %s , Type: %s, "
                      "Hint: kind: %s , attributes %s , visibility: %s "),
                    button,
                    var.variablesReference,
                    var.name,
                    value,
                    var.type,
                    var.presentationHint.kind,
                    attributes,
                    var.presentationHint.visibility),
                dbg_DAP::LogPaneLogger::LineType::UserDisplay);
        #endif

            if (!pDAPWatch)
                continue;

            if (pDAPWatch->GetDAPVariableReference() == 0)
                continue;

            AddWatchChildByRequestSequence(
                pDAPWatch,
                requestSeq,
                var);
        }//endfor  variables
    }

//    UpdateDAPWatches(int(cbDebuggerPlugin::DebugWindows::Watches));
//    DispatchNextCallback();
}

// ----------------------------------------------------------------------------
cb::shared_ptr<dbg_DAP::DAPWatch> DBG_DAP_Watches::FindWatchByRequestSequence(
                            cb::shared_ptr<dbg_DAP::DAPWatch> watch,
                            int requestSeq)
// ----------------------------------------------------------------------------
{
    if (not watch)
        return cb::shared_ptr<dbg_DAP::DAPWatch>();

    if (watch->GetDAPChildVariableRequestSequence() == requestSeq)
        return watch;

    const int childCount = watch->GetChildCount();

    for (int child = 0; child < childCount; ++child)
    {
        cb::shared_ptr<dbg_DAP::DAPWatch> childWatch =
            cb::static_pointer_cast<dbg_DAP::DAPWatch>(
                watch->GetChild(child));

        cb::shared_ptr<dbg_DAP::DAPWatch> found =
            FindWatchByRequestSequence(childWatch, requestSeq);

        if (found)
            return found;
    }

    return cb::shared_ptr<dbg_DAP::DAPWatch>();
}

// ----------------------------------------------------------------------------
cb::shared_ptr<dbg_DAP::DAPWatch> DBG_DAP_Watches::FindWatchByRequestSequence(int requestSeq)
// ----------------------------------------------------------------------------
{
    if (requestSeq <= 0)
        return cb::shared_ptr<dbg_DAP::DAPWatch>();

    for (auto it = m_DAP_watches.begin(); it != m_DAP_watches.end(); ++it)
    {
        cb::shared_ptr<dbg_DAP::DAPWatch> found =
            FindWatchByRequestSequence(*it, requestSeq);

        if (found)
            return found;
    }

    return cb::shared_ptr<dbg_DAP::DAPWatch>();
}

// ----------------------------------------------------------------------------
void DBG_DAP_Watches::AppendNullChild(cbWatch::Pointer watch)
// ----------------------------------------------------------------------------
{
    if (!watch)
        return;

    cb::shared_ptr<dbg_DAP::DAPWatch> childWatch(
        new dbg_DAP::DAPWatch(m_pProject, m_pLogger, "...", false));

    childWatch->SetValue(_("Updating..."));
    childWatch->SetHasBeenExpanded(true);

    // Parent first, child second.
    cbWatch::AddChild(watch, childWatch);
}

// ----------------------------------------------------------------------------
// implement class InfoRegisters : public Action
// ----------------------------------------------------------------------------
// only tested on mingw/pc/win env
DBG_DAP_InfoRegisters::DBG_DAP_InfoRegisters(cbDebuggerPlugin* plugin, dbg_DAP::LogPaneLogger* logger,  wxString disassemblyFlavor)
    : m_plugin(plugin),
      m_pLogger(logger),
      m_disassemblyFlavor(disassemblyFlavor),
      m_parsed_reg_names(false),
      m_parsed_reg_values(false)
{
}
// ----------------------------------------------------------------------------
DBG_DAP_InfoRegisters::~DBG_DAP_InfoRegisters()
// ----------------------------------------------------------------------------
{
}

// ----------------------------------------------------------------------------
void DBG_DAP_InfoRegisters::OnCPURegistersResponse(std::map<wxString,wxString>& registerDataMap, std::map<wxString,wxString>& registerInterpretationMap)
// ----------------------------------------------------------------------------
{
    if (registerDataMap.size())
    {

        if(not registerDataMap.size())
            m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__, ("No register-values in the output"));
        else
        {
            m_parsed_reg_names = m_parsed_reg_values = true;

            // or32 register string parser
            if(m_disassemblyFlavor == _T("set disassembly-flavor or32"))
            {
                //-ParseOutputFromOR32gdbPort(output);
            }
            else    // use generic parser - this may work for other platforms or you may have to write your own
            {
                int isize = registerDataMap.size();
                m_pLogger->LogDAPMsgType(__PRETTY_FUNCTION__, __LINE__,
                                 wxString::Format("InfoRegisters size: %d",isize),dbg_DAP::LogPaneLogger::LineType::UserDisplay);

                regNames.Clear();
                regValues.Clear();

                for (const auto& regItem : registerDataMap)
                {
                    wxString regName = regItem.first;
                    wxString value = regItem.second;
                    regNames.Add(regName);
                    regValues.Add(value);
                }
            }//endElse
        }//endElse
    }//endIf registerVariablesMap.size

    if (m_parsed_reg_names && m_parsed_reg_values)
    {
        cbCPURegistersDlg* pDialog = Manager::Get()->GetDebuggerManager()->GetCPURegistersDialog();
        for ( unsigned ii = 0;  (ii < regNames.GetCount()) and ( ii < regValues.GetCount()); ++ii )
        {
            // Do not want the titles
            if (regNames[ii].StartsWith("Floating")) continue;
            if (regNames[ii].StartsWith("General"))  continue;

            unsigned long int addrL;
            wxString addr = regValues[ii];
            addr.ToULong(&addrL, 16);
            // Show DAP response text as an interpretation
            wxString intrprtn = registerInterpretationMap[regNames[ii]];
            //-pDialog->SetRegisterValue(regNames[ii], addr, wxEmptyString);
            pDialog->SetRegisterValue(regNames[ii], addr, intrprtn);
            if (regNames[ii] == "eflags")
            {
                wxString hexStr = BinStrToHexStr(regValues[ii]);
                if (not hexStr.empty())
                    pDialog->SetRegisterValue(regNames[ii], hexStr, wxString());
            }
        }
    }

}//end OnVarRegisters

#include <bitset>
// ----------------------------------------------------------------------------
wxString DBG_DAP_InfoRegisters::BinStrToHexStr(const wxString &binaryStr)
// ----------------------------------------------------------------------------
{
    // Check if the binary string has a "0b" prefix
    if (!binaryStr.StartsWith("0b"))
    {
        //throw std::invalid_argument("Invalid binary string format. Expected prefix '0b'.");
        return wxString();
    }

    // Remove the "0b" prefix
    wxString binary = binaryStr.Mid(2);

    // Ensure the binary string length is a multiple of 4 by padding with leading zeros
    while (binary.length() % 4 != 0) {
        binary = "0" + binary;
    }

     wxString hexStr = "0x";  // Start with '0x' prefix

    // Convert each 4-bit segment to a hexadecimal digit
    for (size_t i = 0; i < binary.length(); i += 4) {
        wxString nibble = binary.Mid(i, 4);
        std::bitset<4> bits(std::string(nibble.mb_str()));
        hexStr << wxString::Format("%X", bits.to_ulong());
    }

    return hexStr;
}

// "==================================================================================================================="
// "          ____       _      ____      _____  __     __  _____   _   _   _____   ____      _____   _   _   ____     "
// "         |  _ \     / \    |  _ \    | ____| \ \   / / | ____| | \ | | |_   _| / ___|    | ____| | \ | | |  _ \    "
// "         | | | |   / _ \   | |_) |   |  _|    \ \ / /  |  _|   |  \| |   | |   \___ \    |  _|   |  \| | | | | |   "
// "         | |_| |  / ___ \  |  __/    | |___    \ V /   | |___  | |\  |   | |    ___) |   | |___  | |\  | | |_| |   "
// "         |____/  /_/   \_\ |_|       |_____|    \_/    |_____| |_| \_|   |_|   |____/    |_____| |_| \_| |____/    "
// "                                                                                                                   "
// "==================================================================================================================="
