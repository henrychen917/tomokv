"""Build an isolated owner unit with store observation at real entry points."""
from pathlib import Path
import shutil
import subprocess

root = Path(__file__).resolve().parents[1]
work = root / 'build' / 's3-trace'
work.mkdir(parents=True, exist_ok=True)
for folder in ['src','tools','third_party']:
    shutil.copytree(root/folder,work/folder,dirs_exist_ok=True)
shutil.copyfile(root/'Makefile',work/'Makefile')
(work/'tests').mkdir(exist_ok=True)
for pattern in ('*.mk','v13_s2_native.cc','v13_s2_owner.inc','v13_s3_trace.cc'):
    for source in (root/'tests').glob(pattern):
        shutil.copyfile(source,work/'tests'/source.name)

def edit(file,old,new):
    path = work / 'src' / 'store' / file
    text = path.read_text()
    assert text.count(old)==1,(file,old)
    path.write_text(text.replace(old,new))

edit('flatstore.h','namespace tomo {',
     'namespace tomo {\ninline void (*s3_observe)(uint64_t,Slice) = nullptr;')
for file,signature,arg in [
    ('flatstore.h','KvObj* find(uint64_t h, Slice key) {','key'),
    ('flatstore.h','KvObj* find_no_touch(uint64_t h, Slice key) {','key'),
    ('flatstore.h','KvObj* find_resident(uint64_t h, Slice key) const {','key'),
    ('flatstore.h','KvObj* find_without_touch(uint64_t h, Slice key) {','key'),
    ('flatstore.h','KvObj* find_notify(uint64_t h, Slice key, FlatNotifySink* sink) {','key'),
    ('flatstore.h','OverwriteResult try_overwrite(uint64_t h, Slice key, Slice val) {','key'),
    ('flatstore.h','InsertResult insert(uint64_t h, KvObj* o) {','o->key()'),
    ('flatstore.h','bool erase(uint64_t h, Slice key) {','key'),
    ('flatstore.h','TtlResult set_expire(uint64_t h, Slice key, int64_t expire_at_ms) {','key'),
]:
    edit(file,signature,signature+'\n        if (s3_observe) s3_observe(h,'+arg+');')
subprocess.run(['make','-j24','TOMO_STRICT_ENGINE_LINK=0',
                'CXXFLAGS=-std=c++20 -O0 -g0 -march=native -pthread',
                'build/v13-s3-trace'],cwd=work,check=True)
subprocess.run(['build/v13-s3-trace'],cwd=work,check=True)
