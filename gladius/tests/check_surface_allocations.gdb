set debuginfod enabled off
set pagination off
start
python
import gdb

depth = 0
allocations = 0
calls = {}
entry_names = tuple('gladius::nodes::InstrumentedCpuVisitor::' + name
                    for name in ('evaluate', 'evaluateTrace'))

class Allocation(gdb.Breakpoint):
    def stop(self):
        global allocations
        frame = gdb.newest_frame()
        while frame is not None:
            if frame.name() in entry_names:
                allocations += 1
                if allocations == 1:
                    print(gdb.execute('bt 10', to_string=True))
                break
            frame = frame.older()
        return False

allocators = [Allocation(name, internal=True) for name in (
    '__libc_malloc', '__libc_calloc', '__libc_realloc', '__libc_memalign',
    'aligned_alloc', 'posix_memalign',
)]
for point in allocators:
    if point.pending:
        raise gdb.GdbError('Allocator symbol not resolved: ' + point.location)
    point.enabled = False

class Exit(gdb.FinishBreakpoint):
    def close(self):
        global depth
        depth -= 1
        if depth == 0:
            for point in allocators:
                point.enabled = False

    def stop(self):
        self.close()
        return False

    def out_of_scope(self):
        self.close()

class Entry(gdb.Breakpoint):
    def stop(self):
        global depth
        thread = gdb.selected_thread().global_num
        if depth and thread != allocators[0].thread:
            raise gdb.GdbError('Concurrent evaluation is outside this allocation check')
        calls[self.location] = calls.get(self.location, 0) + 1
        Exit(gdb.newest_frame(), internal=True)
        if depth == 0:
            for point in allocators:
                point.thread = thread
                point.enabled = True
        depth += 1
        return False

for name in entry_names:
    Entry(name, internal=True)
end
continue
python
print('Prepared evaluator entries:', calls, '; allocator calls:', allocations)
if len(calls) != 2 or not all(calls.values()) or allocations or depth:
    raise gdb.GdbError('Prepared evaluation allocation check failed')
end
quit $_exitcode
