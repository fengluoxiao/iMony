// HarmonyOS' musl variant does not export the cancellation functions Mesa references.
int pthread_cancel(unsigned long thread){ (void)thread; return 38; } // ENOSYS
int pthread_setcanceltype(int type,int*previous){ (void)type; if(previous)*previous=0; return 0; }
