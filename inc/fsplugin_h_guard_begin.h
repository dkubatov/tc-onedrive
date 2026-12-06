/* Подмена WIN32_FIND_DATA -> WIN32_FIND_DATAA на время включения fsplugin.h (см. od.h). */
#ifdef WIN32_FIND_DATA
#  undef WIN32_FIND_DATA
#  define OD_REDEF_FIND_DATA
#endif
#define WIN32_FIND_DATA WIN32_FIND_DATAA
