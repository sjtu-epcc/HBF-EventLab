"""Export an immutable GGUF view for the controlled PyTorch adapter."""
import argparse
import hashlib
import json
from pathlib import Path
from host import digest


def sha(path):
    with path.open('rb') as source:
        return hashlib.file_digest(source,'sha256').hexdigest()


def save(path, content):
    path.write_text(json.dumps(content,ensure_ascii=False,indent=2)+'\n',encoding='utf-8')


def export(model, inv_file, catalog, out):
    out.mkdir()
    contract=json.loads(catalog.read_text(encoding='utf-8'))['models']['F1']
    inv=json.loads(inv_file.read_text(encoding='utf-8'))
    if sha(model)!=contract['source_model_sha256'] or inv['model_sha256']!=contract['source_model_sha256'] or digest(inv['logical'])!=inv['logical_inventory_hash']:
        raise ValueError('INPUT_IDENTITY_MISMATCH')
    selection=[v for v in inv['views'] if v['name']==contract['source_tensor']]
    if len(selection)!=1: raise ValueError('UNKNOWN_ALIAS_OVERLAP')
    view=selection[0]
    if (view['shape']!=contract['ggml_ne'] or view['dtype']!='f16' or not view['contiguous'] or
        view['strides_bytes']!=['2','2048'] or view['extent']!=contract['raw_weight_bytes']): raise ValueError('UNSUPPORTED_READ_VIEW')
    storage=next(s for s in inv['logical']['storages'] if s['storage_id']==view['storage_id'])
    start=int(storage['origin']['file_offset'])+int(view['offset']);length=int(view['extent'])
    if int(view['offset'])+length>int(storage['valid_bytes']) or not storage['readonly']: raise ValueError('INVALID_READ_FOOTPRINT')
    with model.open('rb') as f:
        f.seek(start);data=f.read(length)
    if len(data)!=length:raise ValueError('INVALID_READ_FOOTPRINT')
    (out/'weight.f16').write_bytes(data)
    save(out/'source-inventory.json',{k:inv[k] for k in ('logical','logical_inventory_hash','views','adapter_inventory_hash','model_sha256')})
    metadata={'schema':'gpu_ra.f1_export.v1','model_sha256':inv['model_sha256'],'inventory_sha256':sha(out/'source-inventory.json'),
              'logical_inventory_hash':inv['logical_inventory_hash'],'source_file_offset':str(start),'source_view':view,'selected':storage,
              'torch_weight_shape':contract['torch_weight_shape'],'transform':'none','raw_bytes':str(length),'sha256':sha(out/'weight.f16')}
    save(out/'metadata.json',metadata);return metadata


if __name__=='__main__':
    p=argparse.ArgumentParser()
    for arg in ('model','inventory','catalog','output'):p.add_argument('--'+arg,required=True,type=Path)
    a=p.parse_args();print(json.dumps(export(a.model,a.inventory,a.catalog,a.output)))
