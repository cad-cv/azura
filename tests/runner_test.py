# Check result classification without launching a guest.
# Run directly to validate the serial and exit status contract.
from run import classify

passed = ['TEST_PASS demo']
for status, lines, expected in [
    (0, passed, None),
    (1, passed, 'unexpected-exit'),
    (0, [], 'unexpected-exit'),
    (0, ['TEST_PASS other'], 'unexpected-exit'),
    (1, ['TEST_FAIL: assertion'], 'assertion'),
    (1, ['KERNEL PANIC'], 'panic'),
    (None, passed, 'timeout'),
]:
    if classify('demo', status, lines) != expected:
        raise SystemExit('FAIL runner (assertion)')
print('PASS runner')
