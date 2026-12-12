#!/usr/bin/env python3
"""Decision tests use full synthetic grids, including failures hidden by averages."""
import copy
import importlib.util
import pathlib
import unittest

ROOT=pathlib.Path(__file__).resolve().parents[1]
spec=importlib.util.spec_from_file_location('summary',ROOT/'tools/strictorder_ubench_summary.py')
summary=importlib.util.module_from_spec(spec); spec.loader.exec_module(summary)

def fixture():
    cells={}
    for shape in summary.SHAPES:
        for arm in summary.ARMS:
            row={name:0.0 for name in summary.METRICS}
            row.update(throughput_ops_s=1e6,plumbing_cycles_per_op=100,hold_p99_ns=2000,
                       steward_cpu_pct_box=0.5,dagger=False)
            if arm[0]=='EPOCH': row['hold_p99_ns']=arm[1]*2000
            cells[shape+arm]=row
    return cells

class Decisions(unittest.TestCase):
    def test_all_pass_smallest_delta(self):
        v=summary.decide(fixture())
        self.assertEqual((v['EPOCH'],v['EXACT-16'],v['delta_us'],v['selection']),('PASS','PASS',2,'EXACT-16'))
    def test_every_budget_boundary(self):
        for n in [32,64,128]:
            for d in [1,16]:
                with self.subTest(n=n,d=d):
                    f=fixture(); cell=f[(n,d,1.0,'uniform',300,'EPOCH',2)]
                    cell['plumbing_cycles_per_op']=summary.budget(n,d)
                    self.assertEqual(summary.decide(f)['EPOCH'],'PASS')
                    cell['plumbing_cycles_per_op']+=0.01
                    self.assertEqual(summary.decide(f)['EPOCH'],'FAIL')
    def test_single_exec_cell_cannot_hide_in_median(self):
        f=fixture(); f[(128,16,1.0,'uniform',3000,'EPOCH',2)]['plumbing_cycles_per_op']=621
        self.assertEqual(summary.decide(f)['EPOCH'],'FAIL')
    def test_hold_and_cpu_select_next_delta(self):
        f=fixture(); f[(128,16,0.5,'zipf',1000,'EPOCH',2)]['hold_p99_ns']=6001
        self.assertEqual(summary.decide(f)['delta_us'],5)
        f[(128,1,1.0,'uniform',3000,'EPOCH',5)]['steward_cpu_pct_box']=1.0001
        self.assertEqual(summary.decide(f)['delta_us'],10)
        f[(128,16,1.0,'zipf',300,'EPOCH',10)]['hold_p99_ns']=30001
        self.assertEqual(summary.decide(f)['EPOCH'],'FAIL')
    def test_cpu_is_already_percent_of_whole_box(self):
        f=fixture(); f[(128,1,0.5,'uniform',300,'EPOCH',2)]['steward_cpu_pct_box']=1
        self.assertEqual(summary.decide(f)['delta_us'],2)
    def test_delta_requires_within_one_percent(self):
        f=fixture()
        for key,row in f.items():
            if key[0]==128 and key[-2:]==('EPOCH',2): row['throughput_ops_s']=989999
        self.assertEqual(summary.decide(f)['delta_us'],5)
    def test_exact_must_pass_both_depths_every_cell(self):
        for d in [1,16]:
            f=fixture(); row=f[(128,d,0.5,'zipf',3000,'EXACT-16',0)]
            row['throughput_ops_s']=970000
            self.assertEqual(summary.decide(f)['EXACT-16'],'PASS')
            row['throughput_ops_s']-=1
            self.assertEqual(summary.decide(f)['EXACT-16'],'FAIL')
    def test_exact_hold_threshold(self):
        f=fixture(); row=f[(128,16,1.0,'uniform',1000,'EXACT-16',0)]
        row['hold_p99_ns']=2800
        self.assertEqual(summary.decide(f)['EXACT-16'],'PASS')
        row['hold_p99_ns']+=1
        self.assertEqual(summary.decide(f)['EXACT-16'],'FAIL')
    def test_no_holds_is_not_divide_by_zero(self):
        f=fixture()
        for row in f.values(): row['hold_p99_ns']=0
        self.assertEqual(summary.decide(f)['EXACT-16'],'PASS')
        f[(128,1,1.0,'uniform',300,'EXACT-16',0)]['hold_p99_ns']=1
        self.assertEqual(summary.decide(f)['EXACT-16'],'FAIL')
    def test_missing_or_extra_grid_cannot_pass(self):
        f=fixture(); f.pop(next(iter(f)))
        self.assertEqual(summary.decide(f)['status'],'INCOMPLETE')
        f=fixture(); f[(16,16,1.0,'uniform',300,'EPOCH',2)]=next(iter(f.values()))
        self.assertEqual(summary.decide(f)['status'],'INCOMPLETE')
    def rows(self):
        row=dict(next(iter(fixture().values())))
        row.update(threads=32,D=1,w=0.5,keys='uniform',c_exec_ns=300,scheme='NONE',delta_us=0,
                   correctness='PASS',topology='fused',group_every=16,blind_writes=False,
                   key_count=1048576,cpus=list(range(32)),requested_seconds=5,
                   box_physical_cores=128,cycle_clock='invariant_tsc')
        rows=[copy.deepcopy(row),copy.deepcopy(row)]
        for i,r in enumerate(rows): r['repeat']=i
        return rows
    def test_dagger_exact_five_percent(self):
        rows=self.rows(); rows[0]['throughput_ops_s']=975000; rows[1]['throughput_ops_s']=1025000
        self.assertTrue(next(iter(summary.medians(rows).values()))['dagger'])
        rows[0]['throughput_ops_s']+=1
        self.assertFalse(next(iter(summary.medians(rows).values()))['dagger'])
    def test_incomplete_duplicate_and_incompatible_repeats(self):
        rows=self.rows()
        with self.assertRaises(ValueError): summary.medians(rows[:1])
        rows[1]['repeat']=0
        with self.assertRaises(ValueError): summary.medians(rows)
        rows=self.rows(); rows[1]['cpus']=[1]
        with self.assertRaises(ValueError): summary.medians(rows)
        rows=self.rows(); rows[1]['plumbing_cycles_per_op']=float('nan')
        with self.assertRaises(ValueError): summary.medians(rows)

if __name__=='__main__': unittest.main()
