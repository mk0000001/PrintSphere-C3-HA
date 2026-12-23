from pathlib import Path
import sys,types,importlib.util,unittest,asyncio
ROOT=(Path(__file__).resolve().parents[1]/'custom_components/printsphere_bridge')
pkg=types.ModuleType('bridge');pkg.__path__=[str(ROOT)];sys.modules['bridge']=pkg
from bridge.profile import validate_profile,validate_origin,infer_prefix,action_payload,ProfileError
class Profiles(unittest.TestCase):
 def base(self,**kw):return dict(enabled=True,backend=2,name='H2C',prefix='',host='192.168.0.100',serial='testprinter',access_code='12345678',**kw)
 def test_10(self):
  for i in range(1,11):self.assertEqual(validate_profile(i,self.base(),{})['serial'],'TESTPRINTER')
  for i in (0,11,True):
   with self.assertRaises(ProfileError):validate_profile(i,self.base(),{})
 def test_secret_rejection_generic(self):
  p=self.base();p['access_code']='SECRET\nVALUE'
  with self.assertRaises(ProfileError) as e:validate_profile(1,p,{})
  self.assertNotIn('SECRET',str(e.exception))
 def test_duplicate(self):
  p=validate_profile(1,self.base(),{})
  with self.assertRaises(ProfileError):validate_profile(2,p,{'1':p})
 def test_disabled(self):
  p=self.base();p.update(enabled=False,host='',serial='',access_code='')
  self.assertFalse(validate_profile(10,p,{})['enabled'])
 def test_ha_prefix(self):
  self.assertEqual(infer_prefix(['sensor.p_print_status','sensor.p_print_progress'],0),'p')
  with self.assertRaises(ProfileError):infer_prefix(['sensor.p_print_status','sensor.renamed'],0)
 def test_origin(self):
  self.assertEqual(validate_origin('https://ha.example/'),'https://ha.example')
  for s in ('ftp://ha.example','https://user:pass@ha.example','https://ha.example/api','https://ha.example?token=abc'):
   with self.assertRaises(ProfileError):validate_origin(s)
 def test_atomic_payload(self):
  p=validate_profile(1,self.base(cover_entity='image.source'),{})
  data=action_payload(1,p,'https://ha.example','image.resized')
  self.assertEqual(data['cover_entity'],'image.resized');self.assertEqual(p['cover_entity'],'image.source')
  self.assertEqual(data['access_code'],'12345678');self.assertFalse(data['keep_access_code'])
 def test_diagnostics(self):
  spec=importlib.util.spec_from_file_location('diag',ROOT/'diagnostics.py');m=importlib.util.module_from_spec(spec);spec.loader.exec_module(m)
  class Entry:options={'printers':{'1':Profiles().base()}}
  result=asyncio.run(m.async_get_config_entry_diagnostics(None,Entry()))
  for secret in ('12345678','TESTPRINTER','192.168.0.100'):self.assertNotIn(secret,str(result))
if __name__=='__main__':unittest.main()
