// This file is a part of Julia. License is MIT: https://julialang.org/license
import { stackProbe } from './stack-probe.mjs';
postMessage(await stackProbe());
