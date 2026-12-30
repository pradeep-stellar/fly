int add(int a, int b) {
    return a + b;
}

static int mul(int a, int b) {
    return a * b;
}

int main(void) {
    return add(2, 3) + mul(2, 3);
}
