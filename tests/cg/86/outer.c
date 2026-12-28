int cg86_inner(int n);

int cg86_outer(int n) { return cg86_inner(n) + 1; }
