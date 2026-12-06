#undef WIN32_FIND_DATA
#ifdef OD_REDEF_FIND_DATA
#  undef OD_REDEF_FIND_DATA
#  ifdef UNICODE
#    define WIN32_FIND_DATA WIN32_FIND_DATAW
#  else
#    define WIN32_FIND_DATA WIN32_FIND_DATAA
#  endif
#endif
