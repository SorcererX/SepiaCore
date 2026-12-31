#ifndef SENSORINTERFACE_H
#define SENSORINTERFACE_H
#include<vector>
#include <sepia/comm2/observerall.h>

class FeatureCamera;

// Every capture is also the set of comm2 observers it implements, so main() can give any capture to a Receiver.
class SensorInterface : public virtual sepia::comm2::ObserverAll
{
    public:
        // Virtual: main() deletes the capture through this class, and the capture's destructor must run
        // (AsiCapture closes the cameras and removes its streams there).
        virtual ~SensorInterface() = default;
        static bool isAllTerminated();
        static void terminateAll();
        static void joinAll();
        virtual void stop() = 0;
        virtual void join() = 0;
        virtual void start() = 0;
        virtual bool isTerminated() = 0;
        // The cameras whose settings can be read and set generically (camera_msgs.proto); valid after start().
        virtual std::vector< FeatureCamera* > featureCameras()
        {
            return {};
        }

        SensorInterface( const SensorInterface& ) = delete;
        SensorInterface& operator=( const SensorInterface& ) = delete;
    protected:
        SensorInterface();
    private:
        static std::vector< SensorInterface* > sm_instances;
};

#endif // SENSORINTERFACE_H
