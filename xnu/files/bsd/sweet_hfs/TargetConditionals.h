#ifndef __TARGETCONDITIONALS__
#define __TARGETCONDITIONALS__
/* Minimal macOS-flavor TargetConditionals.h (matches the macOS SDK header the
 * iosxs8 stage script copies into sweet_hfs).  Static, no compiler builtins. */
#define TARGET_OS_MAC               1
#define TARGET_OS_OSX               1
#define TARGET_OS_IPHONE            0
#define TARGET_OS_IOS               0
#define TARGET_OS_SIMULATOR         0
#define TARGET_OS_EMBEDDED          0
#define TARGET_OS_TV                0
#define TARGET_OS_WATCH             0
#define TARGET_OS_BRIDGE            0
#define TARGET_OS_MACCATALYST       0
#define TARGET_OS_MACOS             1
#define TARGET_CPU_X86              0
#define TARGET_CPU_X86_64           0
#define TARGET_CPU_ARM              0
#define TARGET_CPU_ARM64            1
#define TARGET_CPU_PPC              0
#define TARGET_CPU_PPC64            0
#define TARGET_CPU_MIPS             0
#define TARGET_CPU_SPARC            0
#define TARGET_CPU_ALPHA            0
#define TARGET_CPU_68K              0
#define TARGET_CPU_IA64             0
#define TARGET_RT_LITTLE_ENDIAN     1
#define TARGET_RT_BIG_ENDIAN        0
#define TARGET_RT_64_BIT            1
#define TARGET_RT_MAC_MACHO         1
#define TARGET_RT_MAC_CFM           0
#define TARGET_RT_MAC_68881         0
#define TARGET_RT_MAC_LC            0
#define TARGET_RT_MAC_46190         0
#define TARGET_RT_MAC_MC680x0       0
#endif
