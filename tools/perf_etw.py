"""Record Windows CPU sampling and GPU activity with Windows Performance Recorder."""
from contextlib import contextmanager
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
from uuid import uuid4


class TraceError(RuntimeError):
    """Windows recording or analysis failed."""


def find_tool(name):
    """Locate an installed Windows Performance Toolkit command."""
    if os.name != 'nt':
        raise TraceError('Windows Performance Toolkit commands require Windows.')
    executable = f'{name}.exe'
    for variable in ('ProgramFiles(x86)', 'ProgramFiles'):
        base = os.environ.get(variable)
        if base:
            installed = Path(base) / 'Windows Kits' / '10' / 'Windows Performance Toolkit' / executable
            if installed.is_file():
                return str(installed)
    on_path = shutil.which(executable)
    if on_path:
        return on_path
    raise TraceError(f'{executable} was not found. Install the Windows Performance Toolkit from the Windows ADK.')


def _wpr(executable, instance, *args, timeout):
    action = args[0].lstrip('-')
    try:
        completed = subprocess.run(
            [executable, *map(str, args), '-instancename', instance],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace',
            timeout=timeout, check=False,
        )
    except OSError as error:
        raise TraceError(f'Could not run WPR to {action} {instance}: {error}') from error
    except subprocess.TimeoutExpired as error:
        raise TraceError(f'WPR timed out while trying to {action} {instance}.') from error
    if completed.returncode:
        code = completed.returncode & 0xffffffff
        output = completed.stdout.strip()
        message = f'WPR could not {action} {instance} (0x{code:08x}).'
        if code in (5, 1314, 0x80070005, 0x80070522, 0xc5585011):
            message += ' Run the capture from an Administrator terminal to enable system profiling.'
        if output:
            message += f'\n{output}'
        raise TraceError(message)


def _cancel(executable, instance):
    try:
        _wpr(executable, instance, '-cancel', timeout=30)
    except TraceError:
        # A failed start or stop can leave no instance to cancel.
        pass


def _save(executable, instance, staged, output):
    try:
        _wpr(executable, instance, '-stop', staged, '-skipPdbGen', timeout=300)
    except (TraceError, KeyboardInterrupt):
        _cancel(executable, instance)
        raise
    try:
        if staged.stat().st_size == 0:
            raise TraceError(f'WPR saved an empty trace for {instance}.')
        staged.rename(output)
    except OSError as error:
        raise TraceError(f'Could not save the WPR trace at {output}: {error}') from error


@contextmanager
def record(path):
    """Record CPU stacks and GPU queues to an ETL around one workload."""
    output = Path(path).resolve()
    if output.suffix.lower() != '.etl':
        raise TraceError('The WPR trace filename must end in .etl.')
    if output.exists():
        raise TraceError(f'The WPR trace already exists at {output}. Choose a new run label.')
    executable = find_tool('wpr')
    instance = f'MP6{uuid4().hex}'
    with tempfile.TemporaryDirectory(prefix='mp6-etw-', dir=output.parent) as temp_dir:
        staged = Path(temp_dir) / output.name
        try:
            # GPU.Verbose includes sampled CPU stacks and DX graphics providers.
            _wpr(executable, instance, '-start', 'CPU.light', '-start', 'GPU',
                 '-filemode', '-recordtempto', temp_dir, timeout=60)
        except (TraceError, KeyboardInterrupt):
            _cancel(executable, instance)
            raise
        try:
            yield
        except BaseException as workload_error:
            try:
                _save(executable, instance, staged, output)
            except TraceError as trace_error:
                raise workload_error from trace_error
            raise
        else:
            _save(executable, instance, staged, output)
