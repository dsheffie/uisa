/* linked lists: reversal (the unroller's rotating values), a merge sort calling through pointers */
void result(unsigned);
struct node { struct node *next; int key; } pool[64];
static int up(const struct node *a, const struct node *b) { return a->key - b->key; }
static int mixed(const struct node *a, const struct node *b) { return ((a->key * 7) & 31) - ((b->key * 7) & 31); }
static struct node *rev(struct node *l) { struct node *p = 0; while(l) { struct node *n = l->next; l->next = p; p = l; l = n; } return p; }
static __attribute__((noinline)) struct node *sort(struct node *l, int (*cmp)(const struct node*, const struct node*)) {
  struct node *a = 0, *b = 0, head, *t = &head;
  if(!l || !l->next) { return l; }
  for(int i = 0; l; i++) { struct node *n = l->next; if(i & 1) { l->next = a; a = l; } else { l->next = b; b = l; } l = n; }
  a = sort(a, cmp); b = sort(b, cmp);
  while(a && b) { if(cmp(a, b) <= 0) { t->next = a; a = a->next; } else { t->next = b; b = b->next; } t = t->next; }
  t->next = a ? a : b;
  return head.next;
}
int main(void) {
  unsigned h = 0, x = 12345;
  for(int i = 0; i < 64; i++) { x = x * 1103515245 + 12345; pool[i].key = (x >> 16) & 1023; pool[i].next = i < 63 ? pool + i + 1 : 0; }
  struct node *l = pool;
  for(int k = 0; k < 20; k++) { l = rev(sort(l, k & 1 ? up : mixed)); for(struct node *p = l; p; p = p->next) { h = h * 31 + p->key; } }
  result(h);
  return 0;
}
