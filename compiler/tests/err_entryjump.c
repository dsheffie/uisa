// expect: at most 4 arguments
entry void a(void) { __gexit(); }
entry void e(void) { a(1, 2, 3, 4, 5); }
