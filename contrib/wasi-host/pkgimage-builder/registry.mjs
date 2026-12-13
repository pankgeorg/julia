// This file is a part of Julia. License is MIT: https://julialang.org/license

const dep = '1093ef8602144a149f4f748b2a34c3af';
const weak = 'fc32336fac004572b41f11f295e8c362';

export const registry = [
  { name: 'WorldDep', uuid: '1093ef8602144a149f4f748b2a34c3af', version: '0.1.0',
    tree: '796f722e53a3ad24c4fb83ca2aedbdc3afa2a0e8',
    source: '5bacc1a3271d309caa8068edf5c3e85813e25e24e652fda1e2bb0cc96e48bf0e',
    workload: 'df4a303ab5b86106ba5295ed097b63da58902f0620193e7d128ce52f2913d54d',
  },
  { name: 'WorldDep', uuid: '1093ef8602144a149f4f748b2a34c3af', version: '0.1.1',
    tree: '4ac26647c36ab9e5604a32ff2ef785deb9f3acb9',
    source: '57faea53cb2ecf3cd091329848d92730d26133346ccb79e4b2658af65445fd88',
    workload: '23b7a42ab42d815d693348acb31f3bcecc23c73c4469cc2b42d1b32308302333',
  },
  { name: 'WorldPkg', uuid: '6a6303fef481432fa8ae8829453b6424', version: '0.1.0',
    tree: '87faaa0f38f2afadea046e2f32d27248212476ac',
    source: 'ebafdf1d011c57726da1fb44d2be515b3d8e896d3c9d32612efa5f04e2889a26',
    workload: '9149f894dde1aeeb1dbb397e8f3ebfeac9b60303c6edeefc522ae74e4c388b6a',
    deps: [dep], weakDeps: [weak], extensions: [{ name: 'WorldExt', triggers: [weak] }],
  },
  { name: 'PCWeak', uuid: 'fc32336fac004572b41f11f295e8c362', version: '0.1.0',
    tree: '0335f410e2b44dd0910ceb69f0df8e6aa957b25d',
    source: 'b03188dd08e021acc2bf635d3edde596cfc987cefccf485b1c6988220e012d4e',
    workload: '546d509d044ae8a24517af88f470a3ceda43071a6b8ff5e7d2b142ac1736286a',
  },
  { name: 'PCLeaf', uuid: 'c35602ea71de4f129978bb6b11c3406e', version: '0.1.0',
    tree: '88aa382054c39ee17972cf9132193ec96664f967',
    source: 'bd72936c28ed3f4db5d0e6792ea41fe502e54a8e32fb8a699f99e54cf1d567d8',
    workload: 'bfc5211cabdab977c7852903668559f6becb46a40ef65cc0ac6c13ede5fccdfd',
  },
  { name: 'MissingLib', uuid: 'a18d72536eb34afaa9f1beed9394e352', version: '0.1.0',
    tree: 'fad8540bf5e1e1d9aa8da57a91d1b2bce48dd908',
    source: '6f23dd9faeb0531694fc726ab8ad7f31ee77ee05c6178c9333ae400759c3e8c1',
    workload: 'fda394701d2c76d7acc777e1d15e663121572cdc05ce63013cf811059e47c55e',
    library: 'libmissing',
  },
];
