/*
Copyright (c) 2012-2015, Kai Hugo Hustoft Endresen <kai.endresen@gmail.com>
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice, this
   list of conditions and the following disclaimer.
2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR
ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

#include <signal.h>
#include <iostream>
#include <string>
#include <vector>
#include "araviscapture.h"
#ifdef SENSORINTERFACE_V4L2
#include "v4l2capture.h"
#endif
#ifdef SENSORINTERFACE_ASI
#include "asicapture.h"
#endif
#include "sensorinterface.h"
#include "cameraservice.h"
#include <sepia/util/progargs.h>
#include <sepia/comm2/receiver.h>
#include <sepia/comm2/scopedmessagesender.h>

using sepia::util::ProgArgs;

// Ctrl+C (SIGINT), and kill, systemd or a shutdown (SIGTERM): stop the cameras, so the streams are removed.
void catch_stop( int a_signal )
{
    signal(a_signal, catch_stop);
    std::cout << ( a_signal == SIGTERM ? "Terminated" : "Ctrl+C interrupted program" ) << std::endl;
    SensorInterface::terminateAll();
}

#ifdef SIGPIPE
void catch_broken_pipe( int )
{
    signal(SIGPIPE, catch_broken_pipe );
    std::cout << "GOT_SIGNAL: Broken Pipe" << std::endl;
    std::cout << "IGNORING..." << std::endl;
}
#endif

int main( int argc, char *argv[] )
{
    std::string output_name = "ARAVIS_IMG";
    int cameras = 0;
    std::string interface = "ARAVIS";


    ProgArgs::init( argc, argv );

    ProgArgs::addOptionDefaults( "interface", &interface, "Interface to use, supported: \"V4L2\", \"ARAVIS\", \"ASI\" (ASI and V4L2 open all their cameras without --cameras)" );
    ProgArgs::addOptionDefaults( "cameras", &cameras, "cameras" );
    ProgArgs::addOptionDefaults( "output_name", &output_name, "Output Group Name" );

    if( ProgArgs::contains( "output_name" ) )
    {
        std::cout << "Using: " << output_name << std::endl;
    }
    signal(SIGINT, catch_stop);
    signal(SIGTERM, catch_stop);
#ifdef SIGPIPE
    signal(SIGPIPE, catch_broken_pipe ); // SIG_IGN
#endif

    SensorInterface* capture = nullptr;

    if( cameras < 1 && interface != "ASI" && interface != "V4L2" )
    {
        ProgArgs::printHelp();
        return 1;
    }

    if( interface == "ARAVIS" )
    {
        capture = new AravisCapture( cameras );
    }
#ifdef SENSORINTERFACE_V4L2
    else if( interface == "V4L2" )
    {
        capture = new V4L2Capture( cameras );
    }
#endif
#ifdef SENSORINTERFACE_ASI
    else if( interface == "ASI" )
    {
        capture = new AsiCapture();
    }
#endif
    else
    {
        ProgArgs::printHelp();
        return 1;
    }

    if( capture )
    {
        capture->start();

        // Messages to the capture are handled here, the frames are acquired in the capture's own threads.
        // The timeout lets the loop notice Ctrl+C without messages.
        sepia::comm2::ScopedMessageSender sender;
        // The cameras' settings, generically (camera_msgs.proto), for every interface; before the receiver, which
        // must not outlive it.
        CameraService service( interface, capture->featureCameras() );
        sepia::comm2::Receiver receiver( capture, 100 );
        receiver.addObserver( &service );
        while( !SensorInterface::isAllTerminated() && receiver.exec() )
        {
        }
    }

    if( capture )
    {
        capture->join();
    }

    std::cout << "NORMAL_EXIT" << std::endl;
    delete capture;
    return 0;
}
