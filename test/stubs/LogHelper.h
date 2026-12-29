// Host stand-in for lib/LogHelper: log messages are dropped in unit tests.
#pragma once

#define DTU_LOGE(...) do { (void)TAG; (void)SUBTAG; } while (0)
#define DTU_LOGW(...) do { (void)TAG; (void)SUBTAG; } while (0)
#define DTU_LOGI(...) do { (void)TAG; (void)SUBTAG; } while (0)
#define DTU_LOGD(...) do { (void)TAG; (void)SUBTAG; } while (0)
