#pragma once

// The application supplies the common CyInsight policy. No runtime or public dependency by default.
#if defined(CYTRANSPORT_HAS_CYINSIGHT)
#    include <CyInsightLib/Macros.hpp>
#    define CYT_INSIGHT_SCOPE(name) CYI_SCOPE(name)
#    define CYT_INSIGHT_THREAD_NAME(name) CYI_THREAD_NAME(name)
#else
#    define CYT_INSIGHT_SCOPE(...) ((void)0)
#    define CYT_INSIGHT_THREAD_NAME(...) ((void)0)
#endif
