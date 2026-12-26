//-#include <iostream>
//-#define WIN32_LEAN_AND_MEAN
//-using namespace std;

//NOTE: Use this cmd to see what TCP sockets are being used: netstat -an | findstr "TCP"

#if !defined(__WIN32) //Markovic
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <unistd.h>
#endif


#include <wx/utils.h>  // wxExecute
#include "wx/string.h"

#include "logmanager.h"
#include "helpers.h"

#define WXF wxString::Format
namespace dbg_DAP
{
// ----------------------------------------------------------------------------
int Find_available_port(int start_port, int end_port)
// ----------------------------------------------------------------------------
{
    #if !defined(_WIN32) //Markovic
    // macOS has no 'ss' command, so ask the OS for a free loopback port instead:
    // bind to port 0 on 127.0.0.1 and read back the port the kernel assigned.
    {
        int sock = ::socket(AF_INET, SOCK_STREAM, 0);
        if (sock >= 0)
        {
            sockaddr_in addr = {};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = 0;
            socklen_t len = sizeof(addr);
            int port = -1;
            if (::bind(sock, (sockaddr*)&addr, sizeof(addr)) == 0 &&
                ::getsockname(sock, (sockaddr*)&addr, &len) == 0)
                port = ntohs(addr.sin_port);
            ::close(sock);
            if (port > 0)
                return port;
        }
    }
    #endif

    LogManager* pLogMgr = Manager::Get()->GetLogManager();
    #if defined(__WIN32)
        wxString command = "cmd /c netstat -ano -p TCP | findstr :49*";
    #else
         wxString command =  "sh -c \"ss -t -a -n | grep :49\"";
    #endif

    wxArrayString output, errors;
    wxExecute(command, output, errors, wxEXEC_SYNC);
    if (errors.GetCount())
    {
        for (wxString err : errors)
            pLogMgr->DebugLogError(WXF("%s:%s", __FUNCTION__, err));
    }

    if (not output.GetCount()) return -1;

    wxString portStr;
    for (int port = start_port; port < end_port; ++port)
    {
        portStr = WXF("%d", port);
        for(wxString result : output)
        {
            if (result.Contains(portStr))
            {
                portStr.Clear();
                break;
            }
        }
        if (not portStr.empty()) break; //found a usable port
    }//endfor port
    if (not portStr.empty())
    {
        return wxAtoi(portStr);
    }
    return -1;

    // No available port found
    return -1;
}
// ----------------------------------------------------------------------------
long long HexStrToBinary(const wxString& hexString) {
// ----------------------------------------------------------------------------
    // Remove the '0x' prefix if it exists
    wxString cleanHexString = hexString;
    if (cleanHexString.StartsWith("0x")) {
        cleanHexString = cleanHexString.Mid(2);
    }

    // Convert the hex string to an integer
    long long hexInt;
    cleanHexString.ToLongLong(&hexInt, 16);

    return hexInt;
}
// ----------------------------------------------------------------------------
bool FindPortArgFormat(const wxString& Executable, wxString& ArgFormat) // (ph 26/01/19)
// ----------------------------------------------------------------------------
{
    // This function executes the specified executable with --help, captures its output
    // using wxExecute with wxEXEC_SYNC, and searches for either port pattern in the combined
    // output. It sets ArgFormat to the first matching pattern found and returns true, or leaves
    // it empty and returns false if neither pattern exists. The search uses case-insensitive
    // matching via Lower() for reliable detection across different output formats.

    ArgFormat = wxString();

    // Execute the program with --help and capture output
    wxArrayString output, errors;
    long exitCode = wxExecute(wxString::Format(wxT("%s --help"), Executable),
                             output, errors,
                             wxEXEC_SYNC | wxEXEC_NODISABLE);

    if (exitCode != 0 || output.IsEmpty()) {
        return false;
    }

    // Scan ONLY stdout (output array) - ignore errors array completely
    wxString helpText;
    for (size_t i = 0; i < output.GetCount(); ++i) {
        helpText += output[i] + wxT("\n");
    }
    // Search for port patterns (case insensitive)
    static const wxString patterns[] = {
        wxT("--port <port>"),
        wxT("--connection listen://localhost:<port>")
    };

    for (size_t i = 0; i < WXSIZEOF(patterns); ++i) {
        if (helpText.Lower().Contains(patterns[i].Lower())) {
            ArgFormat = patterns[i];
            return true;
        }
    }

    return false;
}

// ----------------------------------------------------------------------------
wxString ExtractRegisterHexData(const wxString& line, wxString& restOfString) // (ph 26/10/17)
// ----------------------------------------------------------------------------
{
    wxString text = line;
    text.Trim(false); // Ignore leading whitespace.

    // If extraction fails, leave the original input as the remainder.
    restOfString = line;

    if (text.IsEmpty())
        return wxString();

    size_t end = 0;

    if (text[0] == wxUniChar('{'))
    {
        const int closingBrace = text.Find('}');

        if (closingBrace == wxNOT_FOUND)
            return wxString();

        end = static_cast<size_t>(closingBrace) + 1;
    }
    else
    {
        size_t start = 0;

        if (text.StartsWith(wxT("0x")) || text.StartsWith(wxT("0X")))
            start = 2;
        else if (text.StartsWith(wxT("x")) || text.StartsWith(wxT("X")))
            start = 1;
        else
            return wxString();

        end = start;

        while (end < text.length())
        {
            const wxUniChar ch = text[end];

            const bool isHexDigit =
                (ch >= '0' && ch <= '9') ||
                (ch >= 'a' && ch <= 'f') ||
                (ch >= 'A' && ch <= 'F');

            if (!isHexDigit)
                break;

            ++end;
        }

        if (end == start)
            return wxString();
    }

    restOfString = text.Mid(end);
    return text.Left(end);
}

// ----------------------------------------------------------------------------
bool DecodeDAPMemoryData(const wxString& base64Data,         // (ph 26/10/22) AI
                                std::vector<uint8_t>& bytes,
                                wxString& error)
// ----------------------------------------------------------------------------
{
    // Used by ReadMemory() response
    // This function takes a Base64-encoded string (representing raw memory from
    // the debugger) and converts it back into a sequence of raw bytes.

    // Capacity Calculation: It uses wxBase64DecodedSize to calculate how many bytes
    // the resulting decoded data will occupy. If this calculation fails (returns 0),
    // it sets an error message and returns false.

    // Decoding:
    // It allocates a temporary buffer (decoded) based on the calculated capacity.
    // It calls wxBase64Decode using "Strict" mode to perform the actual conversion
    // from the Base64 string into the byte buffer.
    // If the decoding fails (indicated by wxCONV_FAILED), it sets an error message
    // and returns false.

    // Finalization:
    // Since the calculated capacity is often an estimate, it resizes the decoded
    // vector to the exact length returned by the decode function.
    // It uses bytes.swap(decoded) to efficiently move the decoded data into the
    // output vector without copying the entire memory block.

    bytes.clear();
    error.clear();

    if (base64Data.empty())
        return true;

    const size_t capacity =
        wxBase64DecodedSize(base64Data.Length());

    if (capacity == 0)
    {
        error = wxT("Invalid Base64 memory data.");
        return false;
    }

    std::vector<uint8_t> decoded(capacity);

    const size_t decodedLength = wxBase64Decode(
        decoded.data(),
        decoded.size(),
        base64Data,
        wxBase64DecodeMode_Strict);

    if (decodedLength == wxCONV_FAILED)
    {
        error = wxT("Failed to decode Base64 memory data.");
        return false;
    }

    decoded.resize(decodedLength);
    bytes.swap(decoded);

    return true;
}

// ----------------------------------------------------------------------------
}//end namespace dbg_DAP
// ----------------------------------------------------------------------------
