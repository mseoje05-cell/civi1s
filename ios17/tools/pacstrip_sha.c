#include <CommonCrypto/CommonDigest.h>
unsigned char *SHA1(const unsigned char *d, unsigned long n, unsigned char *o){return CC_SHA1(d,(CC_LONG)n,o);}
unsigned char *SHA256(const unsigned char *d, unsigned long n, unsigned char *o){return CC_SHA256(d,(CC_LONG)n,o);}
unsigned char *SHA384(const unsigned char *d, unsigned long n, unsigned char *o){return CC_SHA384(d,(CC_LONG)n,o);}
