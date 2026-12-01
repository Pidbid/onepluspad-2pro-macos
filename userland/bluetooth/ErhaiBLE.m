// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "ErhaiBLE.h"
#import <CoreBluetooth/CoreBluetooth.h>
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum { Waiting, Scanning, Connecting, Services, Characteristics, Reading, Closing, Done } Phase;

static const char *stageName(Phase phase) {
    const char *names[] = {"controller", "scan", "connect", "services", "characteristics", "read", "disconnect", "done"};
    return names[phase];
}

static NSUUID *peerID(NSString *s) {
    if (s.length != 36) return nil;
    NSUUID *uuid = [[NSUUID alloc] initWithUUIDString:s];
    return uuid && [uuid.UUIDString caseInsensitiveCompare:s] == NSOrderedSame ? uuid : nil;
}

static CBUUID *gattID(NSString *s) {
    if (s.length == 4 || s.length == 8) {
        NSCharacterSet *hex = [NSCharacterSet characterSetWithCharactersInString:@"0123456789abcdefABCDEF"];
        if ([s rangeOfCharacterFromSet:hex.invertedSet].location != NSNotFound) return nil;
    } else if (!peerID(s)) {
        return nil;
    }
    return [CBUUID UUIDWithString:s];
}

@interface ErhaiBLE : NSObject <CBCentralManagerDelegate, CBPeripheralDelegate>
@property(nonatomic, strong) NSUUID *target;
@property(nonatomic, strong) CBUUID *serviceID;
@property(nonatomic, strong) CBUUID *characteristicID;
- (int)runForSeconds:(unsigned)seconds;
@end

@implementation ErhaiBLE {
    dispatch_queue_t _queue;
    dispatch_semaphore_t _done;
    CBCentralManager *_central;
    CBPeripheral *_peer;
    CBService *_service;
    CBCharacteristic *_characteristic;
    NSMutableSet<NSUUID *> *_listed;
    Phase _phase;
    BOOL _sawNonconnectable;
    int _result;
}

- (void)complete {
    _phase = Done;
    _central.delegate = nil;
    _peer.delegate = nil;
    dispatch_semaphore_signal(_done);
}

- (void)finish:(int)result {
    if (_phase == Closing || _phase == Done) return;
    _result = result;
    if (_central.state != CBManagerStatePoweredOn) {
        [self complete];
        return;
    }
    if (_central.isScanning) [_central stopScan];
    if (!_peer || _peer.state == CBPeripheralStateDisconnected) {
        [self complete];
        return;
    }
    _phase = Closing;
    [_central cancelPeripheralConnection:_peer];
    // Cancellation is asynchronous. Allow its delegate callback to arrive
    // even if the connection/discovery deadline has already elapsed.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), _queue, ^{
        if (self->_phase == Closing) {
            fprintf(stderr, "ble stage=disconnect cleanup=callback-timeout\n");
            if (!self->_result) self->_result = 6;
            [self complete];
        }
    });
}

- (void)reportError:(NSError *)error {
    fprintf(stderr, "ble stage=%s error_domain=%s error_code=%ld\n", stageName(_phase),
            error.domain.UTF8String ?: "none", (long)error.code);
    [self finish:1];
}

- (int)runForSeconds:(unsigned)seconds {
    _done = dispatch_semaphore_create(0);
    _queue = dispatch_queue_create("org.erhai.bluetooth.probe", DISPATCH_QUEUE_SERIAL);
    dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, (int64_t)seconds * NSEC_PER_SEC);
    dispatch_async(_queue, ^{
        if (CBManager.authorization != CBManagerAuthorizationAllowedAlways) {
            fprintf(stderr, "ble stage=controller error=permission authorization=%ld\n", (long)CBManager.authorization);
            [self finish:5];
            return;
        }
        self->_listed = [NSMutableSet set];
        self->_central = [[CBCentralManager alloc] initWithDelegate:self queue:self->_queue
            options:@{CBCentralManagerOptionShowPowerAlertKey: @NO}];
    });
    dispatch_after(deadline, _queue, ^{
        if (self->_phase == Done || self->_phase == Closing) return;
        if (!self.target && self->_phase == Scanning) {
            printf("ble stage=scan complete=1 peers=%lu\n", (unsigned long)self->_listed.count);
            [self finish:0];
        } else {
            fprintf(stderr, "ble stage=%s error=timeout%s\n", stageName(self->_phase),
                    self->_sawNonconnectable && self->_phase == Scanning ? " target_advertised_nonconnectable=1" : "");
            [self finish:6];
        }
    });
    // A stalled synchronous framework IPC on the delegate queue must not
    // prevent this CLI from returning after the radio and cleanup deadlines.
    if (dispatch_semaphore_wait(_done, dispatch_time(deadline, 3 * NSEC_PER_SEC))) {
        fprintf(stderr, "ble error=framework-deadline\n");
        return 6;
    }
    return _result;
}

- (void)centralManagerDidUpdateState:(CBCentralManager *)central {
    if (_phase == Done || _phase == Closing) return;
    if (central.state != CBManagerStatePoweredOn) {
        if (_phase == Waiting && (central.state == CBManagerStateUnknown || central.state == CBManagerStateResetting))
            return;
        fprintf(stderr, "ble stage=%s controller_state=%ld\n", stageName(_phase), (long)central.state);
        [self finish:central.state == CBManagerStateUnauthorized ? 5 : 3];
        return;
    }
    if (_phase == Waiting) {
        _phase = Scanning;
        [central scanForPeripheralsWithServices:nil
            options:@{CBCentralManagerScanOptionAllowDuplicatesKey: @(_target != nil)}];
    }
}

- (void)centralManager:(CBCentralManager *)central didDiscoverPeripheral:(CBPeripheral *)peer
     advertisementData:(NSDictionary<NSString *, id> *)ad RSSI:(NSNumber *)rssi {
    if (_phase != Scanning) return;
    NSNumber *connectable = ad[CBAdvertisementDataIsConnectable];
    if (!_target) {
        if ([_listed containsObject:peer.identifier]) return;
        [_listed addObject:peer.identifier];
        NSString *name = ad[CBAdvertisementDataLocalNameKey] ?: peer.name ?: @"";
        // Output stays on one line even for names containing terminal escapes.
        name = [[name componentsSeparatedByCharactersInSet:NSCharacterSet.controlCharacterSet]
                 componentsJoinedByString:@" "];
        printf("ble peer=%s rssi=%ld connectable=%s name=%s\n", peer.identifier.UUIDString.UTF8String,
               (long)rssi.integerValue, connectable ? (connectable.boolValue ? "yes" : "no") : "unknown",
               [name substringToIndex:MIN(name.length, (NSUInteger)80)].UTF8String ?: "");
        return;
    }
    if (![_target isEqual:peer.identifier]) return;
    if (connectable && !connectable.boolValue) { _sawNonconnectable = YES; return; }
    _phase = Connecting;
    _peer = peer;
    _peer.delegate = self;
    [central stopScan];
    puts("ble stage=connect target_found=1");
    [central connectPeripheral:peer options:nil];
}

- (void)centralManager:(CBCentralManager *)central didConnectPeripheral:(CBPeripheral *)peer {
    (void)central;
    if (_phase != Connecting || peer != _peer) return;
    _phase = Services;
    puts("ble stage=services connected=1");
    [peer discoverServices:_serviceID ? @[_serviceID] : nil];
}

- (void)centralManager:(CBCentralManager *)central didFailToConnectPeripheral:(CBPeripheral *)peer
                 error:(NSError *)error {
    (void)central;
    if (peer != _peer) return;
    if (_phase == Closing) [self complete];
    else if (_phase == Connecting) [self reportError:error];
}

- (void)centralManager:(CBCentralManager *)central didDisconnectPeripheral:(CBPeripheral *)peer
                 error:(NSError *)error {
    (void)central;
    if (peer != _peer || _phase == Done) return;
    if (_phase == Closing) [self complete];
    else {
        fprintf(stderr, "ble stage=%s disconnected=1\n", stageName(_phase));
        [self reportError:error];
    }
}

- (void)peripheral:(CBPeripheral *)peer didDiscoverServices:(NSError *)error {
    if (_phase != Services || peer != _peer) return;
    if (error) { [self reportError:error]; return; }
    for (CBService *service in peer.services) {
        printf("ble service=%s\n", service.UUID.UUIDString.UTF8String);
        if (_serviceID && [service.UUID isEqual:_serviceID]) {
            if (_service) {
                fprintf(stderr, "ble stage=services error=ambiguous-service\n");
                [self finish:4];
                return;
            }
            _service = service;
        }
    }
    printf("ble stage=services discovered=%lu\n", (unsigned long)peer.services.count);
    if (!_serviceID) { [self finish:peer.services.count ? 0 : 4]; return; }
    if (!_service) { fprintf(stderr, "ble stage=services error=service-not-found\n"); [self finish:4]; return; }
    _phase = Characteristics;
    [peer discoverCharacteristics:@[_characteristicID] forService:_service];
}

- (void)peripheral:(CBPeripheral *)peer didDiscoverCharacteristicsForService:(CBService *)service
             error:(NSError *)error {
    if (_phase != Characteristics || peer != _peer || service != _service) return;
    if (error) { [self reportError:error]; return; }
    for (CBCharacteristic *c in service.characteristics) {
        if (![c.UUID isEqual:_characteristicID]) continue;
        if (_characteristic) {
            fprintf(stderr, "ble stage=characteristics error=ambiguous-characteristic\n");
            [self finish:4];
            return;
        }
        _characteristic = c;
    }
    if (!_characteristic || !(_characteristic.properties & CBCharacteristicPropertyRead)) {
        fprintf(stderr, "ble stage=characteristics error=%s\n",
                _characteristic ? "not-readable" : "characteristic-not-found");
        [self finish:4];
        return;
    }
    _phase = Reading;
    [peer readValueForCharacteristic:_characteristic];
}

- (void)peripheral:(CBPeripheral *)peer didUpdateValueForCharacteristic:(CBCharacteristic *)c
             error:(NSError *)error {
    if (_phase != Reading || peer != _peer || c != _characteristic) return;
    if (error) { [self reportError:error]; return; }
    if (!c.value) { fprintf(stderr, "ble stage=read error=no-value\n"); [self finish:1]; return; }
    printf("ble stage=read complete=1 bytes=%lu\n", (unsigned long)c.value.length);
    [self finish:0];
}
@end

int erhai_ble_main(int argc, const char *argv[]) {
    @autoreleasepool {
        BOOL list = argc == 3 && !strcmp(argv[1], "--le-list");
        BOOL connect = argc == 4 && !strcmp(argv[1], "--le-connect");
        BOOL read = argc == 6 && !strcmp(argv[1], "--le-read");
        ErhaiBLE *probe = [ErhaiBLE new];
        if (connect || read) probe.target = peerID([NSString stringWithUTF8String:argv[2]]);
        if (read) {
            probe.serviceID = gattID([NSString stringWithUTF8String:argv[3]]);
            probe.characteristicID = gattID([NSString stringWithUTF8String:argv[4]]);
        }
        const char *arg = argc > 1 ? argv[argc - 1] : "";
        char *end = NULL;
        long seconds = strtol(arg, &end, 10);
        if ((!list && !connect && !read) || (!list && !probe.target)
            || (read && (!probe.serviceID || !probe.characteristicID))
            || *arg < '0' || *arg > '9' || *end || seconds < 1 || seconds > 120) {
            fputs("usage: piano-bt-probe --le-list SECONDS | --le-connect UUID SECONDS | "
                  "--le-read UUID SERVICE_UUID CHARACTERISTIC_UUID SECONDS (1..120)\n", stderr);
            return 2;
        }
        setvbuf(stdout, NULL, _IOLBF, 0);
        return [probe runForSeconds:(unsigned)seconds];
    }
}
