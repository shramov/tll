#!/usr/bin/env python3
# vim: sts=4 sw=4 et

import argparse
import logging, logging.config
import signal
import sys
import threading

import tll.logger

from tll.config import Config, Url
from tll.channel import Context
from tll.processor import *

parser = argparse.ArgumentParser(description="Run TLL processor")
parser.add_argument("config", type=str, help="configuration file")
parser.add_argument("-D", dest='defs', metavar='KEY=VALUE', action='append', default=[], help='extra config variables')

def main():
    args = parser.parse_args()
    if '://' not in args.config:
        args.config = 'yaml://' + args.config
    cfg = Config.load(args.config)
    for d in args.defs:
        kv = d.split('=', 1)
        if len(kv) != 2:
            print(f"Invalid KEY=VALUE parameter: '{d}'")
            sys.exit(1)
        cfg[kv[0]] = kv[1]
    cfg.process_imports('processor.include')

    return run(cfg)

def run(cfg):
    tll.logger.configure(cfg.sub('logger', throw=False))

    if tll.logger.pylog.registered:
        logging.basicConfig(level=logging.DEBUG, format='>>> %(asctime)s %(levelname)-7s %(name)s: %(message)s')
    else:
        tll.logger.basicConfig(force=True)

    if 'name' not in cfg:
        cfg['name'] = 'processor'
    context = Context(cfg.sub("processor.defaults", create=False, throw=False) or Config())

    Processor.load_modules(context, cfg)

    p = Processor(cfg, context=context)
    p.open()

    log = tll.logger.Logger("tll.processor")
    def sighandler(sig, _):
        log.info("Termination signal received, closing")
        p.close()

    signal.signal(signal.SIGINT, sighandler)
    signal.signal(signal.SIGTERM, sighandler)

    threads = []
    for w in p.workers:
        def run(worker):
            worker.open()
            worker.run()
        t = threading.Thread(target = run, args=(w,))
        t.start()
        threads.append(t)

    p.run()

if __name__ == "__main__":
    main()
