#include "logging.h"

namespace rs {
namespace log {

namespace {

logger_t g_info_fn    = nullptr;
logger_t g_error_fn   = nullptr;
logger_t g_verbose_fn = nullptr;

}  // namespace

logger_t GetInfoCallback()    { return g_info_fn; }
logger_t GetErrorCallback()   { return g_error_fn; }
logger_t GetVerboseCallback() { return g_verbose_fn; }

void SetInfoCallback(logger_t fn)    { g_info_fn    = fn; }
void SetErrorCallback(logger_t fn)   { g_error_fn   = fn; }
void SetVerboseCallback(logger_t fn) { g_verbose_fn = fn; }

void ClearInfoCallback()             { g_info_fn    = nullptr; }
void ClearErrorCallback()            { g_error_fn   = nullptr; }
void ClearVerboseCallback()          { g_verbose_fn = nullptr; }

}  // namespace log
}  // namespace rs
