#ifndef __DAP_TERMINAL_PANEL_H__
#define __DAP_TERMINAL_PANEL_H__

// System and library includes
#include <wx/textctrl.h>
#include <wx/panel.h>   //Markovic

// CB includes

//-class DAPTerminalManager : public wxDialog //Markovic
// A panel (not a top-level dialog) so it can be docked by Code::Blocks' layout
// manager via cbEVT_ADD_DOCK_WINDOW. As a wxDialog it shows up on macOS as an
// empty separate window on top of the main window.
class DAPTerminalManager : public wxPanel

{
    public:
        DAPTerminalManager(wxWindow    *   parent,
                           wxWindowID      id     = wxID_ANY,
                           const wxString & title = wxEmptyString,
                           const wxPoint & pos    = wxDefaultPosition,
                           const wxSize  & size   = wxDefaultSize,
                           //-long            style  = wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER //Markovic
                           long            style  = wxTAB_TRAVERSAL
                          );
        ~DAPTerminalManager();

        void AppendString(wxString msg);

    private:
        //Responders to standard wxWidgets Messages
        void OnUserInput(wxKeyEvent & ke);

    protected:
        wxTextCtrl * m_txtTerminalCtrl;
        DECLARE_EVENT_TABLE()
};

#endif // __DAP_TERMINAL_PANEL_H__
